// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "dataset_store.h"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <system_error>
#include <utility>

#include "config_files.h"
#include "entry_name.h"
#include "file_write.h"
#include "named_dirs.h"
#include "time_text.h"

namespace oi {
namespace station {
namespace {

namespace fs = std::filesystem;

constexpr char kInfoFile[] = "dataset.json";
constexpr char kCheckFile[] = "check.json";
constexpr char kFilesDir[] = "files";
constexpr char kCocoDir[] = "coco";
constexpr char kOriginalLabelsDir[] = "original-labels";
constexpr std::size_t kMaxPathParts = 4;

bool isKind(const std::string& kind) { return kind == "labeled" || kind == "good_defect"; }

bool readJson(const fs::path& path, Json* out) {
    ConfigText text;
    if (!readConfigText(path.u8string(), &text).ok()) return false;
    *out = Json::parse(text.bytes, nullptr, false);
    return out->is_object();
}

// 小写的扩展名，不带点。
std::string extensionOf(const std::string& path) {
    const std::size_t dot = path.rfind('.');
    return dot == std::string::npos ? "" : foldEntryName(path.substr(dot + 1));
}

// 标注文件，不是图片。
bool isLabelExtension(const std::string& extension) {
    return extension == "txt" || extension == "json";
}

// 读 dataset.json；读不了、种类不认识时返回 false。
bool readInfo(const fs::path& dir, DatasetInfo* out) {
    Json json;
    if (!readJson(dir / kInfoFile, &json) || !json.contains("kind") || !json["kind"].is_string()) {
        return false;
    }
    out->kind = json["kind"].get<std::string>();
    out->labeled_here = json.contains("labeled_here") && json["labeled_here"] == true;
    out->name = dir.filename().u8string();
    out->dir = displayPath(dir.u8string());
    return isKind(out->kind);
}

// FNV-1a，只用来看文件变没变，不防人伪造。
void hashBytes(const void* data, std::size_t size, std::uint64_t* hash) {
    const auto* bytes = static_cast<const unsigned char*>(data);
    for (std::size_t i = 0; i < size; ++i) *hash = (*hash ^ bytes[i]) * 1099511628211ULL;
}

// 数一遍 files/：几个文件、多大、最新的时间。
void scanFiles(const fs::path& files, DatasetInfo* info) {
    fs::file_time_type newest = fs::file_time_type::min();
    const std::size_t root = files.generic_u8string().size() + 1;
    // 每个文件的路径、大小、时间各算一个数加起来，和遍历的顺序无关。只看个数、总大小和最新的时间的话，
    // 改名、挪目录、换成更旧的文件都看不出来。
    std::uint64_t content = 0;
    std::error_code ec;
    for (fs::recursive_directory_iterator it(files, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code entry_error;
        if (!it->is_regular_file(entry_error)) continue;
        const std::uint64_t size = it->file_size(entry_error);
        const fs::file_time_type time = it->last_write_time(entry_error);
        if (entry_error) continue;
        ++info->file_count;
        info->size_bytes += size;
        const std::string file = foldEntryName(it->path().filename().u8string());
        if (isLabelExtension(extensionOf(file)) && file != "classes.txt") info->has_labels = true;
        newest = std::max(newest, time);

        // libc++（macOS）的 file_time_type 用 __int128 计数，先转成 64 位。
        const std::int64_t ticks = static_cast<std::int64_t>(time.time_since_epoch().count());
        const std::string path = it->path().generic_u8string().substr(root);
        std::uint64_t hash = 14695981039346656037ULL;
        hashBytes(path.data(), path.size(), &hash);
        hashBytes(&size, sizeof size, &hash);
        hashBytes(&ticks, sizeof ticks, &hash);
        content += hash;
    }
    info->fingerprint = std::to_string(info->file_count) + "-" + std::to_string(info->size_bytes) +
                        "-" + std::to_string(content);
    if (info->file_count > 0) info->time = toSystemTime(newest);
}

bool readDataset(const fs::path& dir, DatasetInfo* out) {
    DatasetInfo info;
    if (!readInfo(dir, &info)) return false;
    std::error_code ec;
    const fs::file_time_type created = fs::last_write_time(dir / kInfoFile, ec);
    if (!ec) info.time = toSystemTime(created);
    scanFiles(dir / kFilesDir, &info);
    info.state = "unchecked";
    Json check;
    if (readJson(dir / kCheckFile, &check) && check.contains("fingerprint") &&
        check["fingerprint"] == info.fingerprint && check.contains("result") &&
        check["result"].is_object() && check.contains("ok") && check["ok"].is_boolean()) {
        info.state = check["ok"].get<bool>() ? "ready" : "invalid";
        info.check = std::move(check["result"]);
    }
    *out = std::move(info);
    return true;
}

std::vector<std::string> splitPath(const std::string& path) {
    std::vector<std::string> parts;
    std::size_t begin = 0;
    for (;;) {
        const std::size_t end = path.find('/', begin);
        parts.push_back(path.substr(begin, end - begin));
        if (end == std::string::npos) return parts;
        begin = end + 1;
    }
}

Status internalError(const std::string& what, const std::error_code& ec) {
    return Status(StatusCode::kInternal, what + ": " + ec.message());
}

Status noDataset(const std::string& name, std::string* reason) {
    *reason = "dataset_not_found";
    return Status(StatusCode::kNotFound, "no such dataset: " + name);
}

// files 下符合 wanted 的文件，相对路径，用 / 分隔。
template <typename Wanted>
std::vector<std::string> listFiles(const fs::path& files, const Wanted& wanted) {
    std::vector<std::string> found;
    std::error_code ec;
    for (fs::recursive_directory_iterator it(files, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code entry_error;
        if (!it->is_regular_file(entry_error)) continue;
        std::string path = it->path().lexically_relative(files).generic_u8string();
        if (wanted(path)) found.push_back(std::move(path));
    }
    return found;
}

// 先写在数据集目录里再改名：files/ 里不会留下写了一半的文件。
Status replaceInFiles(const fs::path& dir, const std::string& name, const std::string& text) {
    const fs::path partial = temporaryDir(dir);
    Status st = writeFileDurably(partial.u8string(), text);
    std::error_code ec;
    if (st.ok()) {
        const fs::path target = dir / kFilesDir / name;
        renameWithRetry(partial, target, ec);
        if (ec) st = internalError("cannot write " + target.u8string(), ec);
    }
    if (!st.ok()) fs::remove(partial, ec);
    return st;
}

// 把标注文件复制到 original-labels/，做到一半的不算；已经有了就不再复制。
Status keepOriginals(const fs::path& dir, const std::vector<std::string>& labels) {
    const fs::path kept = dir / kOriginalLabelsDir;
    std::error_code ec;
    if (labels.empty() || fs::exists(kept, ec)) return Status::Ok();
    const fs::path staging = temporaryDir(dir);
    for (const std::string& path : labels) {
        const fs::path to = staging / fs::u8path(path);
        fs::create_directories(to.parent_path(), ec);
        if (!ec) fs::copy_file(dir / kFilesDir / fs::u8path(path), to, ec);
        if (ec) break;
    }
    if (!ec) renameWithRetry(staging, kept, ec);
    if (!ec) return Status::Ok();
    const Status st = internalError("cannot copy the original labels to " + kept.u8string(), ec);
    fs::remove_all(staging, ec);
    return st;
}

}  // namespace

bool isValidDatasetPath(const std::string& kind, const std::string& path) {
    const std::vector<std::string> parts = splitPath(path);
    if (parts.size() > kMaxPathParts ||
        !std::all_of(parts.begin(), parts.end(), &isValidEntryName)) {
        return false;
    }
    const std::string extension = extensionOf(parts.back());
    static const char* const kExtensions[] = {"png", "jpg", "jpeg", "bmp",
                                              "pgm", "ppm", "txt",  "json"};
    if (std::none_of(std::begin(kExtensions), std::end(kExtensions),
                     [&](const char* e) { return extension == e; })) {
        return false;
    }
    if (kind != "good_defect") return true;
    return parts.size() > 1 && (parts[0] == "good" || parts[0] == "defect");
}

bool isDatasetImage(const std::string& kind, const std::string& path) {
    return isValidDatasetPath(kind, path) && !isLabelExtension(extensionOf(path));
}

Status readWholeFile(const fs::path& path, std::string* out) {
    std::error_code ec;
    if (!fs::is_regular_file(path, ec)) {
        return Status(StatusCode::kNotFound, "no such file: " + path.u8string());
    }
    std::ifstream in(path, std::ios::binary);
    const std::uintmax_t size = fs::file_size(path, ec);
    std::string bytes(ec ? 0 : static_cast<std::size_t>(size), '\0');
    if (ec || !in || !in.read(&bytes[0], static_cast<std::streamsize>(bytes.size()))) {
        return Status(StatusCode::kInternal, "cannot read " + path.u8string());
    }
    *out = std::move(bytes);
    return Status::Ok();
}

Json datasetJson(const DatasetInfo& info, bool full) {
    const auto field = [&](const char* name, Json missing) {
        return info.check.is_object() && info.check.contains(name) ? info.check[name] : missing;
    };
    Json j;
    j["name"] = info.name;
    j["kind"] = info.kind;
    j["labeled_here"] = info.labeled_here;
    j["state"] = info.state;
    j["size_bytes"] = info.size_bytes;
    j["time"] = formatLocalTime(info.time);
    j["summary"] = field("summary", nullptr);
    j["problem_count"] = field("problem_count", 0);
    if (full) j["problems"] = field("problems", Json::array());
    return j;
}

DatasetStore::DatasetStore(std::string dir, std::size_t max_files)
    : dir_(std::move(dir)), max_files_(max_files) {}

void DatasetStore::cleanUp() {
    std::lock_guard<std::mutex> lock(mutex_);
    const fs::path root = fs::u8path(dir_);
    removeTemporaryDirs(root);
    std::error_code ec;
    for (fs::directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
        removeTemporaryDirs(it->path());  // 收了一半的文件也是这样起名的
    }
}

std::vector<DatasetInfo> DatasetStore::list() const {
    std::vector<DatasetInfo> all;
    std::error_code ec;
    for (fs::directory_iterator it(fs::u8path(dir_), ec), end; !ec && it != end; it.increment(ec)) {
        const std::string name = it->path().filename().u8string();
        DatasetInfo info;
        if (name[0] != '.' && readDataset(it->path(), &info)) all.push_back(std::move(info));
    }
    std::sort(all.begin(), all.end(), [](const DatasetInfo& a, const DatasetInfo& b) {
        return a.time != b.time ? a.time > b.time : a.name < b.name;
    });
    return all;
}

bool DatasetStore::find(const std::string& name, DatasetInfo* out) const {
    fs::path dir;
    return findNamedDir(fs::u8path(dir_), name, &dir) && readDataset(dir, out);
}

bool DatasetStore::peek(const std::string& name, DatasetInfo* out) const {
    fs::path dir;
    return findNamedDir(fs::u8path(dir_), name, &dir) && readInfo(dir, out);
}

Status DatasetStore::create(const std::string& name, const std::string& kind, DatasetInfo* out,
                            std::string* reason) {
    reason->clear();
    if (!isValidEntryName(name)) {
        *reason = "bad_name";
        return Status(StatusCode::kInvalidArgument, "not a valid dataset name: " + name);
    }
    if (!isKind(kind)) {
        return Status(StatusCode::kInvalidArgument, "kind must be labeled or good_defect");
    }
    std::lock_guard<std::mutex> lock(mutex_);
    const fs::path root = fs::u8path(dir_);
    std::error_code ec;
    fs::create_directories(root, ec);
    if (ec) return internalError("cannot create the directory " + dir_, ec);
    if (nameTaken(root, name)) {
        *reason = "dataset_exists";
        return Status(StatusCode::kAlreadyExists, "a dataset named '" + name + "' already exists");
    }
    const fs::path staging = temporaryDir(root);
    const fs::path target = root / fs::u8path(name);
    fs::create_directories(staging / kFilesDir, ec);
    if (ec) return internalError("cannot create the directory " + staging.u8string(), ec);
    Json info;
    info["format"] = "openinspect.dataset";
    info["version"] = 1;
    info["kind"] = kind;
    Status st = writeFileDurably((staging / kInfoFile).u8string(), info.dump(2) + "\n");
    if (st.ok()) {
        renameWithRetry(staging, target, ec);
        if (ec) st = internalError("cannot create the dataset " + target.u8string(), ec);
    }
    if (!st.ok()) {
        fs::remove_all(staging, ec);
        return st;
    }
    if (!readDataset(target, out)) {
        return Status(StatusCode::kInternal, "cannot read the dataset back: " + target.u8string());
    }
    return Status::Ok();
}

Status DatasetStore::putFile(const std::string& name, const std::string& path,
                             const std::string& bytes, std::string* reason) {
    reason->clear();
    fs::path dir;
    DatasetInfo info;
    if (!findNamedDir(fs::u8path(dir_), name, &dir) || !readInfo(dir, &info)) {
        return noDataset(name, reason);
    }
    const auto bad_path = [&](const std::string& why) {
        *reason = "bad_path";
        return Status(StatusCode::kInvalidArgument, why + ": " + path);
    };
    if (!isValidDatasetPath(info.kind, path)) {
        return bad_path("not a valid path in a dataset");
    }
    if (info.labeled_here && isLabelExtension(extensionOf(path))) {
        *reason = "labeled_here";
        return Status(StatusCode::kFailedPrecondition,
                      "the dataset was labeled in the UI and only takes images now");
    }
    const fs::path files = dir / kFilesDir;
    const fs::path target = files / fs::u8path(path);
    fs::path partial;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (file_counts_.count(name) == 0) {
            DatasetInfo scanned;
            scanFiles(files, &scanned);
            file_counts_[name] = scanned.file_count;
        }
        partial = dir / fs::u8path(kTemporaryPrefix + ("file-" + std::to_string(++next_partial_)));
    }
    std::error_code ec;
    for (fs::path parent = target.parent_path(); parent != files; parent = parent.parent_path()) {
        if (fs::is_regular_file(parent, ec)) return bad_path("a file is in the way");
    }
    if (fs::is_directory(target, ec)) return bad_path("a directory is in the way");
    fs::create_directories(target.parent_path(), ec);
    if (ec) return internalError("cannot create a directory in " + files.u8string(), ec);
    // 先写在旁边再改名：断在一半时不会留下半张图。写的时候不拿锁，几个文件能一起传。
    FileWriter file;
    Status st = file.open(partial.u8string());
    if (st.ok()) st = file.write(bytes.data(), bytes.size());
    if (st.ok()) st = file.finish(false);
    if (st.ok()) {
        std::lock_guard<std::mutex> lock(mutex_);
        const bool exists = fs::exists(target, ec);
        std::size_t& count = file_counts_[name];
        if (!exists && count >= max_files_) {
            *reason = "too_many_files";
            st = Status(StatusCode::kFailedPrecondition,
                        "a dataset holds at most " + std::to_string(max_files_) + " files");
        } else {
            renameWithRetry(partial, target, ec);
            if (ec) {
                st = internalError("cannot write " + target.u8string(), ec);
            } else if (!exists) {
                ++count;
            }
        }
    }
    if (!st.ok()) {
        file.close();
        fs::remove(partial, ec);
    }
    return st;
}

std::vector<std::string> DatasetStore::images(const DatasetInfo& dataset) const {
    std::vector<std::string> paths =
        listFiles(fs::u8path(dataset.dir) / kFilesDir,
                  [&](const std::string& path) { return isDatasetImage(dataset.kind, path); });
    std::sort(paths.begin(), paths.end());
    return paths;
}

Status DatasetStore::imageFile(const std::string& name, const std::string& path, std::string* file,
                               std::string* reason) const {
    reason->clear();
    DatasetInfo info;
    if (!peek(name, &info)) return noDataset(name, reason);
    if (!isDatasetImage(info.kind, path)) {
        *reason = "bad_path";
        return Status(StatusCode::kInvalidArgument, "not the path of an image: " + path);
    }
    const fs::path full = fs::u8path(info.dir) / kFilesDir / fs::u8path(path);
    std::error_code ec;
    if (!fs::is_regular_file(full, ec)) {
        *reason = "file_not_found";
        return Status(StatusCode::kNotFound, "no such file: " + path);
    }
    *file = full.u8string();
    return Status::Ok();
}

Status DatasetStore::readImage(const std::string& name, const std::string& path, std::string* bytes,
                               std::string* reason) const {
    std::string file;
    Status st = imageFile(name, path, &file, reason);
    if (st.ok()) st = readWholeFile(fs::u8path(file), bytes);
    if (st.code() == StatusCode::kNotFound && reason->empty()) *reason = "file_not_found";
    return st;
}

Status DatasetStore::saveLabels(const std::string& name, const std::string& text) {
    std::lock_guard<std::mutex> lock(mutex_);
    fs::path dir;
    DatasetInfo info;
    if (!findNamedDir(fs::u8path(dir_), name, &dir) || !readInfo(dir, &info)) {
        return Status(StatusCode::kNotFound, "no such dataset: " + name);
    }
    if (info.labeled_here) return replaceInFiles(dir, kLabelsFile, text);

    // 顺序不能换：先留一份原来的，新的写好了再删，全做完才记下来。
    const fs::path files = dir / kFilesDir;
    const std::vector<std::string> originals = listFiles(
        files, [](const std::string& path) { return isLabelExtension(extensionOf(path)); });
    Status st = keepOriginals(dir, originals);
    if (st.ok()) st = replaceInFiles(dir, kLabelsFile, text);
    if (!st.ok()) return st;
    std::error_code ec;
    for (const std::string& path : originals) {
        const fs::path file = files / fs::u8path(path);
        // 刚写好的那个。Windows、macOS 不分大小写，原来叫 Annotations.json 的也是它。
        if (fs::equivalent(file, files / kLabelsFile, ec)) continue;
        fs::remove(file, ec);
        if (ec) return internalError("cannot delete " + file.u8string(), ec);
        // 空了的目录（labels/）也删，不空的删不掉，不用管。
        for (fs::path parent = file.parent_path(); parent != files; parent = parent.parent_path()) {
            if (!fs::remove(parent, ec)) break;
        }
    }
    if (file_counts_.count(name) != 0) {
        DatasetInfo scanned;
        scanFiles(files, &scanned);
        file_counts_[name] = scanned.file_count;
    }
    Json json;
    if (!readJson(dir / kInfoFile, &json)) {
        return Status(StatusCode::kInternal, "cannot read " + (dir / kInfoFile).u8string());
    }
    json["labeled_here"] = true;
    return replaceFileDurably((dir / kInfoFile).u8string(), json.dump(2) + "\n");
}

Status DatasetStore::saveSuggestions(const std::string& name, const std::string& text) {
    std::lock_guard<std::mutex> lock(mutex_);
    fs::path dir;
    if (!findNamedDir(fs::u8path(dir_), name, &dir)) {
        return Status(StatusCode::kNotFound, "no such dataset: " + name);
    }
    return replaceFileDurably((dir / kSuggestionsFile).u8string(), text);
}

Status DatasetStore::saveCheck(const std::string& name, const std::string& fingerprint, bool ok,
                               const Json& result, const std::string& coco_dir) {
    fs::path dir;
    if (!findNamedDir(fs::u8path(dir_), name, &dir)) {
        return Status(StatusCode::kNotFound, "no such dataset: " + name);
    }
    std::error_code ec, ignored;
    fs::remove_all(dir / kCocoDir, ec);
    if (!ec && !coco_dir.empty() && fs::is_directory(fs::u8path(coco_dir), ignored)) {
        renameWithRetry(fs::u8path(coco_dir), dir / kCocoDir, ec);
    }
    if (ec) return internalError("cannot write " + (dir / kCocoDir).u8string(), ec);
    Json check;
    check["fingerprint"] = fingerprint;
    check["ok"] = ok;
    check["result"] = result;
    return replaceFileDurably((dir / kCheckFile).u8string(), dumpJson(check) + "\n");
}

Status DatasetStore::remove(const std::string& name, bool* removed) {
    std::lock_guard<std::mutex> lock(mutex_);
    const Status st = removeNamedDir(fs::u8path(dir_), name, removed);
    if (st.ok()) file_counts_.erase(name);
    return st;
}

}  // namespace station
}  // namespace oi
