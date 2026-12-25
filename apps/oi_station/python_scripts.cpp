// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "python_scripts.h"

#include <algorithm>
#include <exception>
#include <filesystem>
#include <system_error>
#include <utility>

#include "file_write.h"
#include "named_dirs.h"
#include "station_log.h"

namespace oi {
namespace station {
namespace {

namespace fs = std::filesystem;

constexpr char kPrefix[] = "python.";

OperatorFactory factoryOf(std::shared_ptr<const python::Script> script) {
    return [script = std::move(script)] { return python::createPythonOperator(script); };
}

// 流程文件里写的东西还对得上吗：看端口、参数，不看给人看的名字和说明。
bool sameInterface(const OperatorInfo& a, const OperatorInfo& b) {
    const auto same_port = [](const PortDef& x, const PortDef& y) {
        return x.name == y.name && x.type == y.type;
    };
    const auto same_choice = [](const ParamChoice& x, const ParamChoice& y) {
        return x.value == y.value;
    };
    const auto same_param = [&](const ParamDef& x, const ParamDef& y) {
        return x.name == y.name && x.default_value == y.default_value && x.min == y.min &&
               x.max == y.max && x.unit == y.unit &&
               std::equal(x.choices.begin(), x.choices.end(), y.choices.begin(), y.choices.end(),
                          same_choice);
    };
    return std::equal(a.inputs.begin(), a.inputs.end(), b.inputs.begin(), b.inputs.end(),
                      same_port) &&
           std::equal(a.outputs.begin(), a.outputs.end(), b.outputs.begin(), b.outputs.end(),
                      same_port) &&
           std::equal(a.params.begin(), a.params.end(), b.params.begin(), b.params.end(),
                      same_param);
}

}  // namespace

PythonScripts::PythonScripts(Registry* registry, Options options)
    : registry_(registry), options_(std::move(options)), store_(options_.dir) {}

class PythonScripts::Using {
public:
    Using(PythonScripts* scripts, python::ScriptReader* reader) : scripts_(scripts) {
        std::lock_guard<std::mutex> lock(scripts_->mutex_);
        scripts_->reader_ = reader;
        if (scripts_->cancelled_) reader->cancel();
    }
    ~Using() {
        std::lock_guard<std::mutex> lock(scripts_->mutex_);
        scripts_->reader_ = nullptr;
    }
    Using(const Using&) = delete;
    Using& operator=(const Using&) = delete;

private:
    PythonScripts* const scripts_;
};

void PythonScripts::load() {
    Status st(StatusCode::kUnavailable, "Python operators are not installed");
    if (!options_.home.empty()) {
        st = python::findRuntime(options_.home, options_.interpreter, &runtime_);
    }
    if (st.ok()) {
        store_.load();
        store_.sweep();
        readAll();
        registerRead();
    }
    std::lock_guard<std::mutex> lock(mutex_);
    loaded_ = true;
    loaded_changed_.notify_all();
}

void PythonScripts::readAll() {
    runtime_.packages = store_.dir();
    read_ = Read{};
    try {
        python::ScriptReader reader(runtime_, options_.dir);
        const Using using_reader(this, &reader);
        read_.status = reader.versions(&read_.versions);
        Registry checked;  // 许可证等检查和真的登记时一样
        if (read_.status.ok()) {
            read_.status = python::registerScripts(&reader, &checked, &read_.scripts);
        }
    } catch (const std::exception& e) {
        read_.status = Status(StatusCode::kInternal, e.what());
    }
}

void PythonScripts::registerRead() {
    Read read = std::exchange(read_, Read{});
    if (!read.status.ok()) read.scripts.clear();
    std::map<std::string, Loaded> scripts;
    for (python::ReadScript& s : read.scripts) {
        if (s.script) {
            registry_->replace(factoryOf(s.script));
        } else {
            logError("[python error] " + s.name + ".py: " + s.problem.text());
        }
        scripts[s.name] = {contentRevision(s.source), std::move(s.script), std::move(s.problem)};
    }

    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& item : scripts_) {
        const auto it = scripts.find(item.first);
        if (it == scripts.end() || !it->second.script) registry_->remove(kPrefix + item.first);
    }
    if (!read.status.ok() && !cancelled_) logError("[python error] " + read.status.message());
    state_ = read.status.ok() ? State::kReady : State::kBroken;
    error_ = read.status;
    versions_ = read.versions;
    packages_ = store_.list();
    scripts_ = std::move(scripts);
}

void PythonScripts::waitLoaded() {
    std::unique_lock<std::mutex> lock(mutex_);
    loaded_changed_.wait(lock, [this] { return loaded_; });
}

void PythonScripts::cancel() {
    std::lock_guard<std::mutex> lock(mutex_);
    cancelled_ = true;
    if (reader_ != nullptr) reader_->cancel();
    store_.cancel();
}

PythonScripts::State PythonScripts::state() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return state_;
}

Status PythonScripts::error() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return error_;
}

python::Versions PythonScripts::versions() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return versions_;
}

std::vector<python::Package> PythonScripts::packages() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return packages_;
}

std::string PythonScripts::pathOf(const std::string& name) const {
    return (fs::u8path(options_.dir) / fs::u8path(name + ".py")).u8string();
}

std::string PythonScripts::logPathOf(const std::string& name) const {
    return (fs::u8path(options_.dir) / ".log" / fs::u8path(name + ".txt")).u8string();
}

PythonScriptInfo PythonScripts::describe(const std::string& name, const Status& st,
                                         const ConfigText& file) const {
    PythonScriptInfo info;
    info.name = name;
    const fs::path path = fs::u8path(pathOf(name));
    std::error_code ec;
    const fs::file_time_type time = fs::last_write_time(path, ec);
    if (!ec) info.time = toSystemTime(time);
    if (st.ok()) {
        info.revision = file.revision;
        info.size_bytes = file.bytes.size();
    } else {
        const std::uintmax_t size = fs::file_size(path, ec);
        if (!ec) info.size_bytes = size;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    if (state_ != State::kReady) return info;
    const auto it = scripts_.find(name);
    if (it != scripts_.end() && it->second.script) info.label = it->second.script->info.label;
    if (!st.ok()) {
        info.problem_code = "bad_script";
        info.problem.message = st.message();
    } else if (it == scripts_.end() || it->second.revision != file.revision) {
        info.problem_code = "not_loaded";
        info.problem.message =
            "the file was changed outside; save it here or restart the service to use it";
    } else if (!it->second.script) {
        info.problem_code = "bad_script";
        info.problem = it->second.problem;
    }
    return info;
}

std::vector<PythonScriptInfo> PythonScripts::list() const {
    std::vector<PythonScriptInfo> out;
    for (const std::string& name : python::listScripts(options_.dir)) {
        ConfigText file;
        const Status st = readConfigText(pathOf(name), &file);
        if (st.code() == StatusCode::kNotFound) continue;  // 刚删掉
        out.push_back(describe(name, st, file));
    }
    return out;
}

bool PythonScripts::find(const std::string& name, PythonScriptInfo* out, ConfigText* file) const {
    // 和目录里实际有的名字比，不拿 name 拼路径。
    const std::vector<std::string> names = python::listScripts(options_.dir);
    if (std::find(names.begin(), names.end(), name) == names.end()) return false;
    ConfigText text;
    const Status st = readConfigText(pathOf(name), &text);
    if (st.code() == StatusCode::kNotFound) return false;
    *out = describe(name, st, text);
    if (file != nullptr) *file = std::move(text);
    return true;
}

std::string PythonScripts::loadedRevision(const std::string& op) const {
    if (op.rfind(kPrefix, 0) != 0) return {};
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = scripts_.find(op.substr(sizeof(kPrefix) - 1));
    return it != scripts_.end() && it->second.script ? it->second.revision : std::string();
}

Status PythonScripts::notReady() const {
    return Status(StatusCode::kUnavailable, state() == State::kBroken
                                                ? error().message()
                                                : "Python operators are not installed");
}

Status PythonScripts::check(const std::string& name, const std::string& source,
                            std::shared_ptr<const python::Script>* script,
                            python::ScriptProblem* problem) {
    if (state() != State::kReady) return notReady();
    // 每次都是新的进程，不受以前的脚本影响。
    python::ScriptReader reader(runtime_, options_.dir);
    const Using using_reader(this, &reader);
    Status st = reader.read(name, source, script, problem);
    if (!st.ok()) return st;
    Registry probe;  // 许可证等检查和真的登记时一样
    st = probe.add(factoryOf(*script));
    if (!st.ok()) {
        problem->message = st.message();
        return Status(StatusCode::kInvalidArgument, st.message());
    }
    return st;
}

Status PythonScripts::save(const std::shared_ptr<const python::Script>& script, bool replacing,
                           bool* interface_changed) {
    std::error_code ec;
    fs::create_directories(fs::u8path(options_.dir), ec);
    if (ec) return Status(StatusCode::kInternal, "cannot create the directory: " + ec.message());
    Status st = replaceFileDurably(pathOf(script->name), script->source);
    if (st.ok()) st = registry_->replace(factoryOf(script));
    if (!st.ok()) return st;
    std::lock_guard<std::mutex> lock(mutex_);
    Loaded& loaded = scripts_[script->name];
    *interface_changed =
        replacing && (!loaded.script || !sameInterface(loaded.script->info, script->info));
    loaded = {contentRevision(script->source), script, {}};
    return st;
}

Status PythonScripts::remove(const std::string& name) {
    std::error_code ec;
    fs::remove(fs::u8path(pathOf(name)), ec);
    if (ec) return Status(StatusCode::kInternal, "cannot delete the script: " + ec.message());
    registry_->remove(kPrefix + name);
    std::lock_guard<std::mutex> lock(mutex_);
    scripts_.erase(name);
    return Status::Ok();
}

Status PythonScripts::changePackages(const std::vector<python::PackageFile>& add,
                                     const std::string& remove, python::PackageProblem* problem,
                                     bool* changed) {
    *changed = false;
    if (state() != State::kReady) return notReady();
    const Status st = store_.change(runtime_, add, remove, problem, changed);
    if (*changed) readAll();
    return st;
}

}  // namespace station
}  // namespace oi
