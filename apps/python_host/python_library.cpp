// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "python_library.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <system_error>
#include <utility>

#include "local_service.h"
#include "oi/platform.h"

namespace oi {
namespace python {
namespace {

namespace fs = std::filesystem;

const char kAnchor = 0;  // 这个库编进程序里，用它找程序自己在哪

constexpr std::size_t kMaxNameLength = 48;
constexpr std::chrono::seconds kReadTime{60};
constexpr char kReaderName[] = "_read";  // 读声明的进程的目录和日志，脚本不能叫这个名字
constexpr std::int64_t kDefaultTimeoutMs = 2000;
constexpr double kMinTimeoutMs = 10;
constexpr double kMaxTimeoutMs = 600000;
#if defined(_WIN32)
constexpr char kInterpreter[] = "runtime/python.exe";
#else
constexpr char kInterpreter[] = "runtime/bin/python3";
#endif

// 全小写的关键字；False、None、True 有大写字母，本来就不行。
constexpr const char* kKeywords[] = {
    "and",    "as",   "assert", "async",  "await",  "break",   "class",    "continue",
    "def",    "del",  "elif",   "else",   "except", "finally", "for",      "from",
    "global", "if",   "import", "in",     "is",     "lambda",  "nonlocal", "not",
    "or",     "pass", "raise",  "return", "try",    "while",   "with",     "yield"};

std::string text(const Json& j, const char* key) { return j.at(key).get<std::string>(); }

std::vector<PortDef> parsePorts(const Json& list) {
    std::vector<PortDef> ports;
    for (const Json& j : list)
        ports.push_back({text(j, "name"), text(j, "type"), text(j, "label")});
    return ports;
}

ParamDef parseParam(const Json& j) {
    ParamDef def;
    def.name = text(j, "name");
    def.description = text(j, "description");
    def.label = text(j, "label");
    def.unit = text(j, "unit");
    const std::string type = text(j, "type");
    const Json& value = j.at("default");
    if (type == "bool") {
        def.default_value = value.get<bool>();
    } else if (type == "std::int64_t") {
        def.default_value = value.get<std::int64_t>();
    } else if (type == "double") {
        def.default_value = value.get<double>();
    } else {
        def.default_value = value.get<std::string>();
    }
    if (j.contains("min")) {
        def.min = j.at("min").get<double>();
        def.max = j.at("max").get<double>();
    }
    for (const Json& choice : j.at("choices")) {
        def.choices.push_back({text(choice, "value"), text(choice, "label")});
    }
    def.advanced = j.at("advanced").get<bool>();
    def.needs_stop = j.at("needs_stop").get<bool>();
    return def;
}

// 写法见 python/openinspect/declare.py 的 describe()。不对时抛异常。
OperatorInfo parseInfo(const std::string& name, const Json& j) {
    OperatorInfo info;
    info.name = "python." + name;
    info.version = text(j, "version");
    info.license = text(j, "license");
    info.summary = text(j, "summary");
    info.label = text(j, "label");
    info.side_effects = j.at("side_effects").get<bool>();
    info.inputs = parsePorts(j.at("inputs"));
    info.outputs = parsePorts(j.at("outputs"));
    for (const Json& param : j.at("params")) info.params.push_back(parseParam(param));

    ParamDef timeout;
    timeout.name = kTimeoutParam;
    timeout.label = "最长时间";
    timeout.description = "The script is stopped and restarted when one run takes longer";
    timeout.default_value = kDefaultTimeoutMs;
    timeout.min = kMinTimeoutMs;
    timeout.max = kMaxTimeoutMs;
    timeout.unit = "ms";
    timeout.advanced = true;
    info.params.push_back(std::move(timeout));
    return info;
}

bool isUtf8(const std::string& s) {
    try {
        Json(s).dump();
        return true;
    } catch (const Json::exception&) {
        return false;
    }
}

Status makeDirectory(const fs::path& dir) {
    std::error_code ec;
    fs::create_directories(dir, ec);
    if (!ec) return Status::Ok();
    return Status(StatusCode::kUnavailable,
                  "cannot create " + dir.u8string() + ": " + ec.message());
}

// 脚本的当前目录，脚本能往里写。
Status makeWorkDirectory(const fs::path& dir) {
    Status st = makeDirectory(dir);
    if (st.ok() && runsAsLocalSystem()) st = allowLocalService(dir.u8string());
    return st.ok() ? st : Status(StatusCode::kUnavailable, st.message());
}

}  // namespace

std::string installedHome() {
    return (fs::u8path(modulePath(&kAnchor)).parent_path() / "python").u8string();
}

Status findRuntime(const std::string& home, const std::string& python, Runtime* out) {
    std::error_code ec;
    const fs::path dir = fs::absolute(fs::u8path(home), ec);
    const fs::path worker = dir / "openinspect" / "worker.py";
    const fs::path program = python.empty() ? dir / fs::u8path(kInterpreter) : fs::u8path(python);
    for (const fs::path& path : {worker, program}) {
        if (!fs::is_regular_file(path, ec)) {
            return Status(StatusCode::kUnavailable,
                          "Python operators are not installed: no " + path.u8string());
        }
    }
    // 解释器可能是链接（venv），不能换成它指的那个，不然找不到装在 venv 里的包。
    out->python = fs::absolute(program, ec).u8string();
    out->worker = worker.u8string();
    out->packages.reset();
    return Status::Ok();
}

bool isValidScriptName(const std::string& name) {
    if (name.empty() || name.size() > kMaxNameLength || name[0] < 'a' || name[0] > 'z') {
        return false;
    }
    const bool plain = std::all_of(name.begin(), name.end(), [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
    });
    return plain &&
           std::find(std::begin(kKeywords), std::end(kKeywords), name) == std::end(kKeywords);
}

std::vector<std::string> listScripts(const std::string& dir) {
    std::vector<std::string> names;
    std::error_code ec;
    for (fs::directory_iterator it(fs::u8path(dir), ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code ignored;
        const std::string name = it->path().stem().u8string();
        // macOS 往 U 盘上拷文件时会多写一个 “._名字.py”，不是脚本。
        if (it->path().extension() == ".py" && name[0] != '.' && it->is_regular_file(ignored)) {
            names.push_back(name);
        }
    }
    std::sort(names.begin(), names.end());
    return names;
}

ScriptReader::ScriptReader(Runtime runtime, std::string dir)
    : runtime_(std::move(runtime)), dir_(std::move(dir)) {}

void ScriptReader::close() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (process_) process_->kill();
    process_.reset();
}

void ScriptReader::cancel() {
    std::lock_guard<std::mutex> lock(mutex_);
    cancelled_ = true;
    if (process_) process_->kill();
}

Status ScriptReader::ask(Json message, Json* reply) {
    if (!process_) {
        const fs::path dir = fs::absolute(fs::u8path(dir_));
        const fs::path work = dir / ".work" / kReaderName;
        Status st = makeWorkDirectory(work);
        if (st.ok()) st = makeDirectory(dir / ".log");
        if (!st.ok()) return st;
        const std::string log = (dir / ".log" / (kReaderName + std::string(".txt"))).u8string();
        trimLog(log);
        std::lock_guard<std::mutex> lock(mutex_);
        if (cancelled_) return Status(StatusCode::kUnavailable, "cancelled");
        st = PythonProcess::start(runtime_, work.u8string(), log, &process_);
        if (!st.ok()) return st;
    }
    process_->send(std::move(message));
    const Status st = process_->wait(PythonProcess::Clock::now() + kReadTime, reply);
    if (!st.ok()) close();
    return st;
}

Status ScriptReader::versions(Versions* out) {
    Json reply;
    const Status st = ask({{"type", "versions"}}, &reply);
    if (!st.ok()) return Status(StatusCode::kUnavailable, "cannot start Python: " + st.message());
    if (const auto problem = problemOf(reply)) {
        return Status(StatusCode::kUnavailable, "Python does not work: " + problem->text());
    }
    try {
        const Json& versions = reply.at("versions");
        out->python = text(versions, "python");
        out->numpy = text(versions, "numpy");
        out->opencv = versions.at("opencv").is_string() ? text(versions, "opencv") : "";
    } catch (const std::exception& e) {
        return Status(StatusCode::kInternal, std::string("bad answer from Python: ") + e.what());
    }
    return Status::Ok();
}

Status ScriptReader::read(const std::string& name, const std::string& source,
                          std::shared_ptr<const Script>* out, ScriptProblem* problem) {
    *problem = ScriptProblem{};
    const auto bad = [problem](std::string message) {
        problem->message = std::move(message);
        return Status(StatusCode::kInvalidArgument, problem->text());
    };
    if (!isValidScriptName(name)) {
        return bad("the file name must be lower-case letters, digits and underscores, at most " +
                   std::to_string(kMaxNameLength) + ", and not a Python keyword");
    }
    // 发给 Python 时不合法的字节会换成别的字符，跑的就不是这份脚本了。
    if (!isUtf8(source)) return bad("the file is not UTF-8, save it again as UTF-8");
    // 先单独确认 Python 是好的，下面出错就是脚本的事。
    if (!process_) {
        Versions ignored;
        const Status st = versions(&ignored);
        if (!st.ok()) return st;
    }
    Json reply;
    Status st = ask({{"type", "describe"}, {"name", name}, {"source", source}}, &reply);
    if (st.code() == StatusCode::kDeadlineExceeded) {
        return bad("importing the script took longer than " + std::to_string(kReadTime.count()) +
                   " s");
    }
    if (!st.ok()) return bad("importing the script crashed: " + st.message());
    if (const auto found = problemOf(reply)) {
        *problem = *found;
        return Status(StatusCode::kInvalidArgument, problem->text());
    }

    auto script = std::make_shared<Script>();
    script->name = name;
    script->source = source;
    script->runtime = runtime_;
    try {
        script->info = parseInfo(name, reply.at("info"));
        const fs::path dir = fs::absolute(fs::u8path(dir_));
        const fs::path work = dir / ".work" / name;
        st = makeWorkDirectory(work);
        if (!st.ok()) return st;
        script->work_dir = work.u8string();
        script->log_path = (dir / ".log" / (name + ".txt")).u8string();
    } catch (const std::exception& e) {
        return Status(StatusCode::kInternal, std::string("bad answer from Python: ") + e.what());
    }
    *out = std::move(script);
    return Status::Ok();
}

Status registerScripts(ScriptReader* reader, Registry* registry, std::vector<ReadScript>* scripts) {
    for (const std::string& name : listScripts(reader->dir())) {
        ReadScript read;
        read.name = name;
        std::ifstream file(fs::u8path(reader->dir()) / fs::u8path(name + ".py"), std::ios::binary);
        read.source.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
        Status st;
        if (file) {
            st = reader->read(name, read.source, &read.script, &read.problem);
            if (st.code() == StatusCode::kUnavailable) return st;
        } else {
            st = Status(StatusCode::kNotFound, "cannot read the file");
        }
        if (st.ok()) {
            st = registry->replace([script = read.script] { return createPythonOperator(script); });
        }
        if (!st.ok()) {
            read.script = nullptr;
            if (read.problem.message.empty()) read.problem.message = st.message();
        }
        scripts->push_back(std::move(read));
    }
    return Status::Ok();
}

}  // namespace python
}  // namespace oi
