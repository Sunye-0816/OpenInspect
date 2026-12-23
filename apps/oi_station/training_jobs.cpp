// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "training_jobs.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <system_error>
#include <utility>

#include "child_process.h"
#include "config_files.h"
#include "file_write.h"
#include "named_dirs.h"
#include "station_log.h"
#include "time_text.h"

namespace oi {
namespace station {
namespace {

namespace fs = std::filesystem;

constexpr char kJobFile[] = "job.json";
constexpr char kWorkerFile[] = "worker.json";
constexpr char kHistoryFile[] = "history.jsonl";
constexpr char kLogFile[] = "log.txt";
constexpr char kOutDir[] = "out";
// 看日志时最多从后面读这么多。
constexpr std::uint64_t kMaxLogBytes = 1024 * 1024;

fs::path jobDir(const std::string& dir, std::int64_t id) {
    return fs::u8path(dir) / fs::u8path(std::to_string(id));
}

// 目录里的任务编号，从新到旧。
std::vector<std::int64_t> jobIds(const std::string& dir) {
    std::vector<std::int64_t> ids;
    if (dir.empty()) return ids;
    std::error_code ec;
    for (fs::directory_iterator it(fs::u8path(dir), ec), end; !ec && it != end; it.increment(ec)) {
        const std::string name = it->path().filename().u8string();
        const bool number =
            !name.empty() && name.size() <= 18 && name[0] != '0' &&
            std::all_of(name.begin(), name.end(), [](char c) { return c >= '0' && c <= '9'; });
        if (number) ids.push_back(std::stoll(name));
    }
    std::sort(ids.rbegin(), ids.rend());
    return ids;
}

bool readJob(const std::string& dir, std::int64_t id, Json* out) {
    ConfigText text;
    if (dir.empty() || !readConfigText((jobDir(dir, id) / kJobFile).u8string(), &text).ok()) {
        return false;
    }
    *out = Json::parse(text.bytes, nullptr, false);
    return out->is_object() && out->contains("state");
}

Status writeJob(const std::string& dir, std::int64_t id, const Json& job) {
    return replaceFileDurably((jobDir(dir, id) / kJobFile).u8string(), dumpJson(job) + "\n");
}

void removeTree(const fs::path& path) {
    std::error_code ec;
    fs::remove_all(path, ec);
    if (ec) logError("[oi_station] cannot delete " + path.u8string() + ": " + ec.message());
}

std::string textOr(const Json& j, const char* name, const std::string& missing) {
    return j.contains(name) && j[name].is_string() ? j[name].get<std::string>() : missing;
}

Json jobError(const Status& st, const std::string& reason) {
    Json error;
    error["code"] = statusCodeName(st.code());
    if (!reason.empty()) error["reason"] = reason;
    error["message"] = st.message();
    return error;
}

}  // namespace

struct JobRunner::Running {
    std::int64_t id = 0;
    std::string dir;  // 所在的 jobs/
    std::string kind;
    std::string task;
    Json job;
    Json history = Json::array();
    std::unique_ptr<ChildProcess> child;
    bool cancelled = false;    // 取消，或者服务退出
    bool heard = false;        // 训练程序说过话
    bool interrupted = false;  // 服务退出
    // 训练程序最后说的
    Json result;
    Json error;
    // 还没推的进度
    bool dirty = false;
    Json epoch_result;
    std::chrono::steady_clock::time_point notified;
};

JobRunner::JobRunner(JobRunnerOptions options) : options_(std::move(options)) {}

JobRunner::~JobRunner() { shutdown(); }

std::chrono::system_clock::time_point JobRunner::now() const {
    return options_.clock ? options_.clock() : std::chrono::system_clock::now();
}

void JobRunner::open(const std::string& dir) {
    std::lock_guard<std::mutex> starting(start_mutex_);
    std::lock_guard<std::mutex> lock(mutex_);
    if (dir == dir_ || running_ != nullptr) return;
    dir_ = dir;
    for (const std::int64_t id : jobIds(dir_)) {
        Json job;
        if (!readJob(dir_, id, &job) || job["state"] != "running") continue;
        // 服务是什么时候断的不知道，用日志最后一次写的时间。
        std::error_code ec;
        const auto last = fs::last_write_time(jobDir(dir_, id) / kLogFile, ec);
        job["state"] = "interrupted";
        job["finished_at"] = formatLocalTime(ec ? now() : toSystemTime(last));
        job["stopping"] = false;
        const Status st = writeJob(dir_, id, job);
        if (!st.ok()) logError("[oi_station] " + st.message());
        removeTree(jobDir(dir_, id) / kOutDir);
    }
}

Status JobRunner::start(JobStart start, Json* job, std::string* reason) {
    reason->clear();
    std::lock_guard<std::mutex> starting(start_mutex_);
    std::string dir;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (shut_down_ || dir_.empty()) {
            return Status(StatusCode::kFailedPrecondition, "training jobs are not available");
        }
        if (running_ != nullptr) {
            *reason = "job_running";
            return Status(StatusCode::kFailedPrecondition,
                          "training job " + std::to_string(running_->id) + " is running");
        }
        dir = dir_;
    }
    if (thread_.joinable()) thread_.join();  // 上一个任务的线程，已经做完了

    std::vector<std::int64_t> ids = jobIds(dir);
    auto running = std::make_shared<Running>();
    running->id = ids.empty() ? 1 : ids.front() + 1;
    running->dir = dir;
    running->kind = textOr(start.request, "kind", "");
    running->task = textOr(start.request, "task", "");
    Json& j = running->job;
    j["id"] = running->id;
    j["kind"] = running->kind;
    j["state"] = "running";
    j["request"] = start.request;
    j["started_by"] = start.started_by;
    j["started_at"] = formatLocalTime(now());
    j["finished_at"] = nullptr;
    j["stage"] = "prepare";
    j["progress"] = Json::object();
    j["stopping"] = false;
    j["error"] = nullptr;
    j["result"] = nullptr;

    const fs::path job_dir = jobDir(dir, running->id);
    std::error_code ec;
    fs::create_directories(job_dir / kOutDir, ec);
    if (ec) {
        return Status(StatusCode::kInternal,
                      "cannot create the directory " + job_dir.u8string() + ": " + ec.message());
    }
    Json worker;
    worker["format"] = "openinspect.training_job";
    worker["version"] = 1;
    worker["kind"] = running->kind;
    for (const auto& item : start.worker.items()) worker[item.key()] = item.value();
    worker["out"] = (job_dir / kOutDir).u8string();
    Status st = writeFileDurably((job_dir / kWorkerFile).u8string(), worker.dump(2) + "\n");
    if (st.ok()) st = writeJob(dir, running->id, j);
    if (!st.ok()) {
        removeTree(job_dir);
        return st;
    }
    // 只留最近的，连同刚开始的这个。
    while (!ids.empty() && ids.size() + 1 > options_.keep_jobs) {
        removeTree(jobDir(dir, ids.back()));
        ids.pop_back();
    }

    std::lock_guard<std::mutex> lock(mutex_);
    running_ = running;
    *job = j;
    notify(*running);
    thread_ = std::thread(
        [this, running, s = std::move(start)]() mutable { run(running, std::move(s)); });
    return Status::Ok();
}

void JobRunner::run(const std::shared_ptr<Running>& running, JobStart start) {
    const fs::path job_dir = jobDir(running->dir, running->id);
    const std::string out_dir = (job_dir / kOutDir).u8string();
    ChildOptions child_options;
    child_options.program = start.program;
    child_options.args = std::move(start.args);
    child_options.args.push_back((job_dir / kWorkerFile).u8string());
    child_options.env = std::move(start.env);
    child_options.work_dir = out_dir;
    child_options.log_path = (job_dir / kLogFile).u8string();
    child_options.low_priority = start.low_priority;
    child_options.on_line = [this, running](const std::string& line) { onLine(*running, line); };
    std::unique_ptr<ChildProcess> child;
    Status st = ChildProcess::start(std::move(child_options), &child);
    if (!st.ok()) {
        const Status broken(StatusCode::kInternal,
                            "cannot start the training program: " + st.message());
        finish(*running, "failed", jobError(broken, "environment_broken"), nullptr);
        return;
    }
    ChildProcess* process = child.get();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        running->child = std::move(child);
        if (running->cancelled) process->kill();  // 起的时候就取消了
    }
    const ChildResult exit = process->wait();

    Json error;
    Json result;
    {
        // 从这里起取消不了：下面要收结果。
        std::lock_guard<std::mutex> lock(mutex_);
        running->child.reset();
        if (running->cancelled) {
            error = nullptr;
        } else if (!running->error.is_null()) {
            error = running->error;
        } else if (!running->heard && !start.silent_exit_reason.empty()) {
            error = jobError(Status(StatusCode::kUnavailable, start.silent_exit_message),
                             start.silent_exit_reason);
        } else if (running->result.is_null() || exit.exit_code != 0) {
            error = jobError(
                Status(StatusCode::kInternal, "the training program exited with code " +
                                                  std::to_string(exit.exit_code) + ", see the log"),
                "crashed");
        } else {
            result = running->result;
        }
    }
    if (result.is_null()) {
        finish(*running, error.is_null() ? "cancelled" : "failed", error, nullptr);
        return;
    }
    std::string reason;
    if (start.publish) st = start.publish(out_dir, &result, &reason);
    if (st.ok()) {
        finish(*running, "done", nullptr, result);
        return;
    }
    // 训练可能跑了一夜，收不走的结果留着，能手工拿出来。
    st = Status(st.code(), st.message() + " (the files are kept in " + out_dir + ")");
    finish(*running, "failed", jobError(st, reason), nullptr, true);
}

void JobRunner::onLine(Running& running, const std::string& line) {
    const Json message = Json::parse(line, nullptr, false);
    if (!message.is_object()) return;
    const std::string type = textOr(message, "type", "");
    std::lock_guard<std::mutex> lock(mutex_);
    if (running.cancelled) return;
    running.heard = true;
    if (type == "progress") {
        running.job["stage"] = textOr(message, "stage", textOr(running.job, "stage", ""));
        Json progress = Json::object();
        for (const char* key :
             {"fraction", "remaining_sec", "epoch", "epochs", "done_bytes", "total_bytes"}) {
            if (message.contains(key) && message[key].is_number()) progress[key] = message[key];
        }
        if (progress.contains("fraction")) {
            progress["fraction"] = std::clamp(progress["fraction"].get<double>(), 0.0, 1.0);
        }
        running.job["progress"] = std::move(progress);
    } else if (type == "history") {
        Json entry = message;
        entry.erase("type");
        std::ofstream file(jobDir(running.dir, running.id) / kHistoryFile,
                           std::ios::binary | std::ios::app);
        file << dumpJson(entry) << "\n";
        running.history.push_back(entry);
        running.epoch_result = std::move(entry);
    } else if (type == "result" && message.contains("result") && message["result"].is_object()) {
        running.result = message["result"];
        return;
    } else if (type == "error") {
        running.error = Json::object();
        running.error["code"] = textOr(message, "code", "Internal");
        const std::string reason = textOr(message, "reason", "");
        if (!reason.empty()) running.error["reason"] = reason;
        running.error["message"] = textOr(message, "message", "");
        return;
    } else {
        return;
    }
    running.dirty = true;
    if (std::chrono::steady_clock::now() - running.notified >= options_.progress_interval) {
        notify(running);
    }
}

void JobRunner::notify(Running& running) {
    running.dirty = false;
    running.notified = std::chrono::steady_clock::now();
    const Json epoch_result = std::exchange(running.epoch_result, Json());
    if (options_.on_change) options_.on_change(running.job, epoch_result);
}

void JobRunner::finish(Running& running, const std::string& state, const Json& error,
                       const Json& result, bool keep_out) {
    if (!keep_out) removeTree(jobDir(running.dir, running.id) / kOutDir);
    std::lock_guard<std::mutex> lock(mutex_);
    running.job["state"] = state == "cancelled" && running.interrupted ? "interrupted" : state;
    running.job["finished_at"] = formatLocalTime(now());
    running.job["stopping"] = false;
    running.job["error"] = error;
    running.job["result"] = result;
    const Status st = writeJob(running.dir, running.id, running.job);
    if (!st.ok()) logError("[oi_station] " + st.message());
    running_.reset();  // 界面看到做完了就能开始下一个，所以先放开再推
    notify(running);
    finished_.notify_all();
}

Json JobRunner::current() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return running_ == nullptr ? Json() : running_->job;
}

std::vector<Json> JobRunner::list(std::int64_t before, std::size_t limit, bool* more) const {
    std::lock_guard<std::mutex> lock(mutex_);
    *more = false;
    std::vector<Json> jobs;
    for (const std::int64_t id : jobIds(dir_)) {
        if (before > 0 && id >= before) continue;
        Json job;
        if (running_ != nullptr && running_->id == id) {
            job = running_->job;
        } else if (!readJob(dir_, id, &job)) {
            continue;
        }
        if (jobs.size() == limit) {
            *more = true;
            break;
        }
        jobs.push_back(std::move(job));
    }
    return jobs;
}

bool JobRunner::find(std::int64_t id, Json* job, Json* history) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (running_ != nullptr && running_->id == id) {
        *job = running_->job;
        if (history != nullptr) *history = running_->history;
        return true;
    }
    if (id <= 0 || !readJob(dir_, id, job)) return false;
    if (history != nullptr) {
        *history = Json::array();
        std::ifstream file(jobDir(dir_, id) / kHistoryFile, std::ios::binary);
        for (std::string line; std::getline(file, line);) {
            Json entry = Json::parse(line, nullptr, false);  // 断电时最后一行可能只有一半
            if (entry.is_object()) history->push_back(std::move(entry));
        }
    }
    return true;
}

bool JobRunner::log(std::int64_t id, std::size_t lines, Json* out, bool* truncated) const {
    std::string dir;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        dir = dir_;
    }
    *out = Json::array();
    *truncated = false;
    std::error_code ec;
    if (id <= 0 || dir.empty() || !fs::exists(jobDir(dir, id) / kJobFile, ec)) return false;
    std::ifstream file(jobDir(dir, id) / kLogFile, std::ios::binary);
    if (!file) return true;  // 训练程序还没起来
    file.seekg(0, std::ios::end);
    const auto size = static_cast<std::uint64_t>(file.tellg());
    const std::uint64_t skipped = size > kMaxLogBytes ? size - kMaxLogBytes : 0;
    file.seekg(static_cast<std::streamoff>(skipped));
    std::vector<std::string> all;
    for (std::string line; std::getline(file, line);) {
        while (!line.empty() && line.back() == '\r') line.pop_back();
        // 进度条用回车反复重写同一行，只留最后的样子。
        const std::size_t rewritten = line.rfind('\r');
        all.push_back(rewritten == std::string::npos ? line : line.substr(rewritten + 1));
    }
    if (skipped > 0 && !all.empty()) all.erase(all.begin());  // 第一行可能不完整
    const std::size_t first = all.size() > lines ? all.size() - lines : 0;
    *truncated = skipped > 0 || first > 0;
    for (std::size_t i = first; i < all.size(); ++i) out->push_back(all[i]);
    return true;
}

Status JobRunner::stop(std::int64_t id, Json* job, std::string* reason) {
    reason->clear();
    if (!find(id, job, nullptr)) {
        *reason = "job_not_found";
        return Status(StatusCode::kNotFound, "no training job " + std::to_string(id));
    }
    std::lock_guard<std::mutex> lock(mutex_);
    const auto cannot = [&](const std::string& why) {
        *reason = "cannot_stop";
        return Status(StatusCode::kFailedPrecondition, why);
    };
    if (running_ == nullptr || running_->id != id || running_->child == nullptr ||
        running_->cancelled) {
        return cannot("the training job is not running");
    }
    if (running_->kind != "train" || (running_->task != "detect" && running_->task != "segment")) {
        return cannot("this job cannot be stopped early, cancel it instead");
    }
    if (running_->job["stage"] != "train") return cannot("the job is not training right now");
    if (running_->history.empty()) return cannot("no epoch has finished yet");
    if (running_->job["stopping"] == false) {
        const Status st = running_->child->writeLine("stop");
        if (!st.ok()) return cannot(st.message());
        running_->job["stopping"] = true;
        notify(*running_);
    }
    *job = running_->job;
    return Status::Ok();
}

Status JobRunner::cancel(std::int64_t id, bool* cancelled) {
    *cancelled = false;
    Json job;
    if (!find(id, &job, nullptr)) {
        return Status(StatusCode::kNotFound, "no training job " + std::to_string(id));
    }
    std::unique_lock<std::mutex> lock(mutex_);
    const std::shared_ptr<Running> running = running_;
    if (running == nullptr || running->id != id) return Status::Ok();
    running->cancelled = true;
    if (running->child != nullptr) running->child->kill();
    finished_.wait(lock, [&] { return running_ != running; });
    *cancelled = running->job["state"] == "cancelled";
    return Status::Ok();
}

void JobRunner::flush() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (running_ != nullptr && running_->dirty &&
        std::chrono::steady_clock::now() - running_->notified >= options_.progress_interval) {
        notify(*running_);
    }
}

void JobRunner::shutdown() {
    std::lock_guard<std::mutex> starting(start_mutex_);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        shut_down_ = true;
        if (running_ != nullptr) {
            running_->interrupted = !running_->cancelled;
            running_->cancelled = true;
            if (running_->child != nullptr) running_->child->kill();
        }
    }
    if (thread_.joinable()) thread_.join();
}

}  // namespace station
}  // namespace oi
