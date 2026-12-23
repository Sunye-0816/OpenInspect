// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "model_library.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <system_error>
#include <thread>
#include <utility>

#include "config_files.h"
#include "entry_name.h"
#include "oi/model_meta.h"
#include "station_log.h"

namespace oi {
namespace station {
namespace {

namespace fs = std::filesystem;

constexpr char kModelFile[] = "model.onnx";
constexpr char kMetaFile[] = "model.json";
constexpr char kReportFile[] = "train_report.json";
constexpr char kCheckpointFile[] = "checkpoint.pth";
// 加 evaluation_only 以前转出来的官方权重，source 里有这句（oi_tools/export_rfdetr.py）。
constexpr char kDoNotShip[] = "do not ship";
constexpr char kImportPrefix[] = ".import-";
constexpr char kDeletePrefix[] = ".delete-";

// C++17
// 没有文件时钟和系统时钟的换算：两个时钟只差一个常数，量一次以后一直用它，同一个文件每次换算出
// 来的时间才一样。
std::chrono::system_clock::time_point toSystemTime(fs::file_time_type t) {
    static const auto offset = std::chrono::system_clock::now().time_since_epoch() -
                               std::chrono::duration_cast<std::chrono::system_clock::duration>(
                                   fs::file_time_type::clock::now().time_since_epoch());
    return std::chrono::system_clock::time_point(
        std::chrono::duration_cast<std::chrono::system_clock::duration>(t.time_since_epoch()) +
        offset);
}

bool isFile(const fs::path& path) {
    std::error_code ec;
    return fs::is_regular_file(path, ec);
}

std::uint64_t directoryBytes(const fs::path& dir) {
    std::uint64_t total = 0;
    std::error_code ec;
    for (fs::recursive_directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code file_error;
        if (!it->is_regular_file(file_error) || it->is_symlink(file_error)) continue;
        const std::uintmax_t size = it->file_size(file_error);
        if (!file_error) total += size;
    }
    return total;
}

// 读一个 model.json，检查规则同推理算子（oi/model_meta.h）。
Status readMeta(const std::string& utf8_path, ModelMeta* meta, Json* json) {
    ConfigText text;
    Status st = readConfigText(utf8_path, &text);
    if (st.ok()) st = parseModelMeta(text.bytes, meta);
    if (!st.ok()) return st;
    // 核心的解析器允许开头有 BOM，nlohmann/json 也允许。
    *json = Json::parse(text.bytes, nullptr, false);
    if (!json->is_object()) return Status(StatusCode::kInvalidArgument, "not a JSON object");
    return Status::Ok();
}

// 读训练报告；不在、读不了、不是 JSON 对象时返回 false。
bool readReport(const std::string& utf8_path, Json* out) {
    ConfigText text;
    if (!readConfigText(utf8_path, &text).ok()) return false;
    *out = Json::parse(text.bytes, nullptr, false);
    if (out->is_object()) return true;
    *out = nullptr;
    return false;
}

bool readModel(const fs::path& dir, ModelInfo* out) {
    ModelInfo info;
    info.name = dir.filename().u8string();
    const bool has_model = isFile(dir / kModelFile);
    const bool has_meta = isFile(dir / kMetaFile);
    if (!has_model && !has_meta) return false;  // 不是模型
    info.dir = displayPath(dir.u8string());
    info.size_bytes = directoryBytes(dir);
    std::error_code ec;
    const fs::file_time_type time = fs::last_write_time(has_model ? dir / kModelFile : dir, ec);
    if (!ec) info.time = toSystemTime(time);
    if (readReport((dir / kReportFile).u8string(), &info.report)) {
        const auto it = info.report.find("suggested_threshold");
        if (it != info.report.end() && it->is_number()) {
            info.suggested_threshold = it->get<double>();
        }
    }
    if (!has_model || !has_meta) {
        info.problem_code = "missing_file";
        info.problem_message = std::string(has_model ? kMetaFile : kModelFile) + " is missing";
        *out = std::move(info);
        return true;
    }
    ModelMeta meta;
    const Status st = readMeta((dir / kMetaFile).u8string(), &meta, &info.meta);
    if (!st.ok()) {
        info.meta = nullptr;
        info.problem_code = "bad_model";
        info.problem_message = st.message();
        *out = std::move(info);
        return true;
    }
    info.evaluation_only =
        meta.evaluation_only || meta.source.find(kDoNotShip) != std::string::npos;
    info.can_continue = !info.evaluation_only && isFile(dir / kCheckpointFile);
    *out = std::move(info);
    return true;
}

bool startsWith(const std::string& s, const std::string& prefix) {
    return s.compare(0, prefix.size(), prefix) == 0;
}

// models/ 下的一个临时目录名，不和已有的重。
fs::path temporaryDir(const fs::path& root, const char* prefix) {
    std::error_code ec;
    for (int n = 1;; ++n) {
        const fs::path path = root / fs::u8path(prefix + std::to_string(n));
        if (!fs::exists(fs::symlink_status(path, ec))) return path;
    }
}

// 改名。Windows
// 上杀毒软件会打开刚写好的文件看一眼，这时改名报没有权限，过一会儿就好，所以多试几次。
void renameWithRetry(const fs::path& from, const fs::path& to, std::error_code& ec) {
    for (int i = 0; i < 20; ++i) {
        fs::rename(from, to, ec);
        if (ec != std::errc::permission_denied) return;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
}

// 挪文件；不在一个盘上时改成复制再删。
Status moveFile(const fs::path& from, const fs::path& to) {
    std::error_code ec;
    renameWithRetry(from, to, ec);
    if (!ec) return Status::Ok();
    if (fs::copy_file(from, to, ec) && !ec) {
        std::error_code ignored;
        fs::remove(from, ignored);
        return Status::Ok();
    }
    return Status(StatusCode::kInternal,
                  "cannot move a file to " + to.u8string() + ": " + ec.message());
}

}  // namespace

std::vector<FlowPaths> readFlowPaths(const StationFile& file) {
    std::vector<FlowPaths> out;
    for (const auto& station : file.stations) {
        ConfigText text;
        if (!readConfigText(station.flow_path, &text).ok()) continue;
        const Json flow = Json::parse(text.bytes, nullptr, false);
        if (!flow.is_object() || !flow.contains("nodes") || !flow["nodes"].is_array()) continue;
        const fs::path base = fs::u8path(station.flow_path).parent_path();
        FlowPaths found;
        found.station = station.id;
        for (const auto& node : flow["nodes"]) {
            if (!node.is_object() || !node.contains("params") || !node["params"].is_object()) {
                continue;
            }
            for (const auto& param : node["params"].items()) {
                const std::string& key = param.key();
                if (key.size() < 5 || key.compare(key.size() - 5, 5, "_path") != 0) continue;
                if (!param.value().is_string()) continue;
                const std::string value = param.value().get<std::string>();
                if (value.empty()) continue;
                // 绝对路径会盖掉前面的 base，和核心加载流程时一样。
                found.paths.push_back(displayPath((base / fs::u8path(value)).u8string()));
            }
        }
        out.push_back(std::move(found));
    }
    return out;
}

std::vector<std::string> stationsUsing(const std::vector<FlowPaths>& flows,
                                       const std::string& dir) {
    // Windows、macOS 上文件名不分大小写。Linux 上也这样比：最多把只差大小写的另一个模型也算上。
    const std::string prefix = foldEntryName(dir) + "/";
    std::vector<std::string> out;
    for (const auto& flow : flows) {
        const bool uses = std::any_of(
            flow.paths.begin(), flow.paths.end(),
            [&](const std::string& path) { return startsWith(foldEntryName(path), prefix); });
        if (uses) out.push_back(flow.station);
    }
    return out;
}

ModelLibrary::ModelLibrary(std::string dir) : dir_(std::move(dir)) {}

void ModelLibrary::cleanUp() {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<fs::path> leftovers;
    std::error_code ec;
    for (fs::directory_iterator it(fs::u8path(dir_), ec), end; !ec && it != end; it.increment(ec)) {
        const std::string name = it->path().filename().u8string();
        if (startsWith(name, kImportPrefix) || startsWith(name, kDeletePrefix)) {
            leftovers.push_back(it->path());
        }
    }
    for (const auto& path : leftovers) {
        fs::remove_all(path, ec);
        if (ec) logError("[oi_station] cannot delete " + path.u8string() + ": " + ec.message());
    }
}

std::vector<ModelInfo> ModelLibrary::list() const {
    std::vector<ModelInfo> models;
    std::error_code ec;
    for (fs::directory_iterator it(fs::u8path(dir_), ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code entry_error;
        if (!it->is_directory(entry_error)) continue;
        if (startsWith(it->path().filename().u8string(), ".")) continue;
        ModelInfo info;
        if (readModel(it->path(), &info)) models.push_back(std::move(info));
    }
    std::sort(models.begin(), models.end(), [](const ModelInfo& a, const ModelInfo& b) {
        return a.time != b.time ? a.time > b.time : a.name < b.name;
    });
    return models;
}

bool ModelLibrary::find(const std::string& name, ModelInfo* out) const {
    // 和目录里实际有的名字比，不拿 name 拼路径：".."、带分隔符的都找不到。
    std::error_code ec;
    for (fs::directory_iterator it(fs::u8path(dir_), ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code entry_error;
        if (it->path().filename().u8string() != name || startsWith(name, ".")) continue;
        return it->is_directory(entry_error) && readModel(it->path(), out);
    }
    return false;
}

bool ModelLibrary::downloadPath(const ModelInfo& model, const std::string& file,
                                std::string* path) {
    if (file != kModelFile && file != kMetaFile && file != kReportFile) return false;
    const std::string full = model.dir + "/" + file;
    if (!isFile(fs::u8path(full))) return false;
    *path = full;
    return true;
}

Status ModelLibrary::import(const std::string& name,
                            const std::map<std::string, std::string>& files, ModelInfo* out,
                            std::string* reason) {
    reason->clear();
    if (!isValidEntryName(name)) {
        *reason = "bad_name";
        return Status(StatusCode::kInvalidArgument, "not a valid model name: " + name);
    }
    ModelMeta meta;
    Json json;
    Status st = readMeta(files.at(kMetaFile), &meta, &json);
    if (!st.ok()) {
        *reason = "bad_model";
        return Status(StatusCode::kInvalidArgument, std::string(kMetaFile) + ": " + st.message());
    }
    const auto report = files.find(kReportFile);
    if (report != files.end() && !readReport(report->second, &json)) {
        *reason = "bad_model";
        return Status(StatusCode::kInvalidArgument,
                      std::string(kReportFile) + " is not a JSON object");
    }

    std::lock_guard<std::mutex> lock(mutex_);
    const fs::path root = fs::u8path(dir_);
    std::error_code ec;
    fs::create_directories(root, ec);
    if (ec) {
        return Status(StatusCode::kInternal,
                      "cannot create the directory " + dir_ + ": " + ec.message());
    }
    const fs::path target = root / fs::u8path(name);
    // exists() 按文件系统自己的规则比大小写；循环补上区分大小写的文件系统。
    bool exists = fs::exists(fs::symlink_status(target, ec));
    for (fs::directory_iterator it(root, ec), end; !exists && !ec && it != end; it.increment(ec)) {
        exists = foldEntryName(it->path().filename().u8string()) == foldEntryName(name);
    }
    if (exists) {
        *reason = "model_exists";
        return Status(StatusCode::kAlreadyExists, "a model named '" + name + "' already exists");
    }
    const fs::path staging = temporaryDir(root, kImportPrefix);
    fs::create_directory(staging, ec);
    if (ec) {
        return Status(StatusCode::kInternal,
                      "cannot create the directory " + staging.u8string() + ": " + ec.message());
    }
    std::vector<std::pair<fs::path, fs::path>> moved;  // 挪到哪、从哪来
    for (const auto& file : files) {
        const fs::path from = fs::u8path(file.second);
        const fs::path to = staging / fs::u8path(file.first);
        st = moveFile(from, to);
        if (!st.ok()) break;
        moved.emplace_back(to, from);
    }
    if (st.ok()) {
        renameWithRetry(staging, target, ec);
        if (ec) {
            st = Status(StatusCode::kInternal,
                        "cannot create the model " + target.u8string() + ": " + ec.message());
        }
    }
    if (!st.ok()) {
        for (const auto& item : moved) moveFile(item.first, item.second);  // 挪回去，换个名字再试
        fs::remove_all(staging, ec);
        return st;
    }
    if (!readModel(target, out)) {
        return Status(StatusCode::kInternal, "cannot read the model back: " + target.u8string());
    }
    return Status::Ok();
}

Status ModelLibrary::remove(const std::string& name, bool* removed) {
    *removed = false;
    std::lock_guard<std::mutex> lock(mutex_);
    ModelInfo info;
    if (!find(name, &info)) return Status::Ok();
    const fs::path root = fs::u8path(dir_);
    // 先改名再删：文件正开着时 Windows 不让改名，这时一个文件都没动；改名以后就不再是模型了。
    const fs::path trash = temporaryDir(root, kDeletePrefix);
    std::error_code ec;
    renameWithRetry(root / fs::u8path(name), trash, ec);
    if (ec) {
        return Status(StatusCode::kFailedPrecondition,
                      "cannot delete the model '" + name + "', is it open? " + ec.message());
    }
    *removed = true;
    fs::remove_all(trash, ec);
    // 名字已经空出来了，剩下的下次启动时再删。
    if (ec) logError("[oi_station] cannot delete " + trash.u8string() + ": " + ec.message());
    return Status::Ok();
}

}  // namespace station
}  // namespace oi
