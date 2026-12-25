// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "python_process.h"

#include <exception>
#include <utility>

#include "local_service.h"

namespace oi {
namespace python {
namespace {

constexpr int kProtocol = 1;
constexpr std::size_t kMaxLineBytes = 64 * 1024 * 1024;
constexpr std::chrono::seconds kExitTime{1};
// 这么短的管子里一定放得下（对方答了上一句，管子是空的），直接写不会等。更长的另起一个线程写，
// 对方卡住了不读的话，等它的人到时间照样能走。
constexpr std::size_t kDirectWriteBytes = 16 * 1024;

ScriptProblem parseProblem(const Json& j) {
    ScriptProblem problem;
    problem.message = j.value("message", std::string());
    if (j.contains("line") && j["line"].is_number_integer()) problem.line = j["line"].get<int>();
    problem.traceback = j.value("traceback", std::string());
    return problem;
}

}  // namespace

std::string ScriptProblem::text() const {
    return line > 0 ? "line " + std::to_string(line) + ": " + message : message;
}

std::optional<ScriptProblem> problemOf(const Json& reply) {
    auto it = reply.find("error");
    if (it == reply.end()) return std::nullopt;
    return parseProblem(*it);
}

Status PythonProcess::start(const Runtime& runtime, const std::string& work_dir,
                            const std::string& log_path, std::unique_ptr<PythonProcess>* out) {
    std::unique_ptr<PythonProcess> process(new PythonProcess());
    PythonProcess* p = process.get();
    ChildOptions options;
    options.program = runtime.python;
    options.args = {"-I", "-X", "utf8", "-u", runtime.worker};
    if (runtime.packages) {
        options.args.insert(options.args.end(), {"--packages", *runtime.packages});
    }
    options.work_dir = work_dir;
    options.log_path = log_path;
    options.as_local_service = runsAsLocalSystem();
    if (options.as_local_service) {
        // 服务的这几个目录它写不了。
        for (const char* name : {"TEMP", "TMP", "USERPROFILE", "APPDATA", "LOCALAPPDATA"}) {
            options.env.emplace_back(name, work_dir);
        }
    }
    options.max_line_bytes = kMaxLineBytes;
    options.on_line = [p](const std::string& line) { p->onLine(line); };
    options.on_end = [p] {
        std::lock_guard<std::mutex> lock(p->mutex_);
        p->ended_ = true;
        p->changed_.notify_all();
    };
    Status st = ChildProcess::start(std::move(options), &process->child_);
    if (st.ok()) *out = std::move(process);
    return st;
}

PythonProcess::~PythonProcess() {
    if (child_) {
        // 还没写完就是它卡住了不读，关不了输入。
        if (writing_) child_->kill();
        // 脚本里打开的文件要写完，所以先让它自己退出。
        child_->closeInput();
        {
            std::unique_lock<std::mutex> lock(mutex_);
            changed_.wait_for(lock, kExitTime, [this] { return ended_; });
        }
        child_->kill();
    }
    if (writer_.joinable()) writer_.join();
}

void PythonProcess::kill() { child_->kill(); }

void PythonProcess::onLine(const std::string& line) {
    // 不是 JSON、id 对不上的不理：回答真丢了的话，等的人会超时。
    Json message = Json::parse(line, nullptr, false);
    if (!message.is_object()) return;
    std::lock_guard<std::mutex> lock(mutex_);
    try {
        const std::string type = message.value("type", std::string());
        if (type == "ready") {
            const int protocol = message.value("protocol", 0);
            if (protocol != kProtocol) {
                wrong_ = "the openinspect package speaks protocol " + std::to_string(protocol) +
                         ", expected " + std::to_string(kProtocol);
            }
        } else if (message.value("id", std::int64_t{0}) != id_) {
            return;
        } else if (type == "slow") {
            slow_ = parseProblem(message);
        } else {
            reply_ = std::move(message);
        }
    } catch (const std::exception&) {
        return;
    }
    changed_.notify_all();
}

void PythonProcess::send(Json message) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        ++id_;
        reply_.reset();
        slow_.reset();
    }
    write(std::move(message));
}

void PythonProcess::answer(Json message) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        reply_.reset();
    }
    write(std::move(message));
}

void PythonProcess::write(Json message) {
    if (writer_.joinable()) writer_.join();
    message["id"] = id_;
    // 不是 UTF-8 的字节（例如条码里的二进制内容）换成 U+FFFD。
    std::string line = message.dump(-1, ' ', false, Json::error_handler_t::replace);
    // 写不进去说明它退出了，wait() 会说。
    if (line.size() < kDirectWriteBytes) {
        static_cast<void>(child_->writeLine(line));
        return;
    }
    writing_ = true;
    writer_ = std::thread([this, line = std::move(line)] {
        static_cast<void>(child_->writeLine(line));
        writing_ = false;
    });
}

Status PythonProcess::wait(Clock::time_point deadline, Json* reply) {
    {
        std::unique_lock<std::mutex> lock(mutex_);
        const bool done = changed_.wait_until(
            lock, deadline, [this] { return reply_ || ended_ || !wrong_.empty(); });
        if (!done) return Status(StatusCode::kDeadlineExceeded, "no answer from Python in time");
        if (!wrong_.empty()) return Status(StatusCode::kUnavailable, wrong_);
        if (reply_) {
            *reply = std::move(*reply_);
            reply_.reset();
            return Status::Ok();
        }
    }
    // 输出断了还没退出的（脚本把它关了），留着也没用。已经在退出的，退出码不变。
    child_->kill();
    const int code = child_->wait().exit_code;
    return Status(StatusCode::kUnavailable,
                  "the Python process ended (exit code " + std::to_string(code) + ")");
}

std::optional<ScriptProblem> PythonProcess::slow(Clock::time_point deadline) {
    std::unique_lock<std::mutex> lock(mutex_);
    changed_.wait_until(lock, deadline, [this] { return slow_ || ended_; });
    return slow_;
}

}  // namespace python
}  // namespace oi
