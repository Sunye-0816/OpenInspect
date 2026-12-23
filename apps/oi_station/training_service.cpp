// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "training_service.h"

#include <filesystem>
#include <system_error>
#include <utility>

#include "config_files.h"
#include "upload_store.h"

namespace oi {
namespace station {
namespace {

namespace fs = std::filesystem;

constexpr char kStateFile[] = "training.json";
constexpr char kDefaultDir[] = "training";
constexpr char kDatasetsDir[] = "datasets";

std::string stringOr(const Json& j, const char* name, const std::string& missing) {
    return j.contains(name) && j[name].is_string() ? j[name].get<std::string>() : missing;
}

Json fieldOr(const Json& j, const char* name, bool (Json::*is_type)() const noexcept,
             Json missing) {
    return j.contains(name) && (j[name].*is_type)() ? j[name] : missing;
}

}  // namespace

TrainingEnvironment readTrainingEnvironment(const std::string& data_dir,
                                            const std::string& software_version) {
    TrainingEnvironment env;
    env.state = "unavailable";
    env.source = nullptr;
    env.versions = Json::object();
    env.devices = Json::array();
    if (data_dir.empty()) return env;
    const fs::path root = fs::u8path(data_dir);
    env.dir = displayPath((root / kDefaultDir).u8string());

    ConfigText text;
    const Status st = readConfigText((root / kStateFile).u8string(), &text);
    if (st.code() == StatusCode::kNotFound) return env;
    env.state = "broken";
    if (!st.ok()) {
        env.error = st;
        return env;
    }
    const Json json = Json::parse(text.bytes, nullptr, false);
    const std::string dir = json.is_object() ? stringOr(json, "dir", "") : "";
    const std::string python = json.is_object() ? stringOr(json, "python", "") : "";
    if (dir.empty() || python.empty() || !fs::u8path(dir).is_absolute() ||
        stringOr(json, "format", "") != "openinspect.training" || !json.contains("version") ||
        json["version"] != 1) {
        env.error = Status(StatusCode::kInvalidArgument, text.path + " is not valid");
        return env;
    }
    env.dir = displayPath(dir);
    env.python = (fs::u8path(dir) / fs::u8path(python)).u8string();
    env.source = fieldOr(json, "source", &Json::is_string, nullptr);
    env.versions = fieldOr(json, "versions", &Json::is_object, Json::object());
    env.devices = fieldOr(json, "devices", &Json::is_array, Json::array());
    std::error_code ec;
    if (!fs::exists(fs::u8path(env.python), ec)) {
        env.error = Status(StatusCode::kNotFound, "the training environment has no " + env.python);
    } else {
        env.state =
            stringOr(json, "software_version", "") == software_version ? "ready" : "outdated";
    }
    return env;
}

TrainingService::TrainingService(TrainingServiceOptions options) : options_(std::move(options)) {}

std::uint64_t TrainingService::freeBytes(const std::string& dir) const {
    return options_.free_bytes ? options_.free_bytes(dir) : freeDiskBytes(dir);
}

void TrainingService::cleanUp() {
    std::shared_ptr<DatasetStore> store;
    std::string reason;
    if (datasets(&store, &reason).ok()) store->cleanUp();
}

Json TrainingService::environmentJson() const {
    const TrainingEnvironment env =
        readTrainingEnvironment(options_.data_dir, options_.software_version);
    Json j;
    j["state"] = env.state;
    j["error"] = nullptr;
    if (!env.error.ok()) {
        j["error"] = {{"code", statusCodeName(env.error.code())}, {"message", env.error.message()}};
    }
    j["dir"] = env.dir;
    j["free_bytes"] = env.dir.empty() ? 0 : freeBytes(env.dir);
    j["versions"] = env.versions;
    j["devices"] = env.devices;
    j["source"] = env.source;
    return j;
}

Status TrainingService::datasets(std::shared_ptr<DatasetStore>* out, std::string* reason) {
    reason->clear();
    const TrainingEnvironment env =
        readTrainingEnvironment(options_.data_dir, options_.software_version);
    // 要更新、要重装的时候，数据集还在，照样能看能放。
    if (env.python.empty()) {
        *reason = "training_unavailable";
        return Status(StatusCode::kFailedPrecondition,
                      "model training is not installed on this computer");
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (datasets_ == nullptr || dir_ != env.dir) {
        dir_ = env.dir;
        datasets_ = std::make_shared<DatasetStore>((fs::u8path(dir_) / kDatasetsDir).u8string());
    }
    *out = datasets_;
    return Status::Ok();
}

Status TrainingService::listDatasets(Json* out, std::string* reason) {
    std::shared_ptr<DatasetStore> store;
    const Status st = datasets(&store, reason);
    if (!st.ok()) return st;
    Json list = Json::array();
    for (const auto& dataset : store->list()) list.push_back(datasetJson(dataset, false));
    *out = Json{{"datasets", std::move(list)}};
    return st;
}

Status TrainingService::getDataset(const std::string& name, Json* out, std::string* reason) {
    std::shared_ptr<DatasetStore> store;
    const Status st = datasets(&store, reason);
    if (!st.ok()) return st;
    DatasetInfo dataset;
    if (!store->find(name, &dataset)) {
        *reason = "dataset_not_found";
        return Status(StatusCode::kNotFound, "no dataset named '" + name + "'");
    }
    *out = Json{{"dataset", datasetJson(dataset, true)}};
    return st;
}

Status TrainingService::createDataset(const std::string& name, const std::string& kind, Json* out,
                                      std::string* reason) {
    std::shared_ptr<DatasetStore> store;
    Status st = datasets(&store, reason);
    if (!st.ok()) return st;
    DatasetInfo dataset;
    st = store->create(name, kind, &dataset, reason);
    if (st.ok()) *out = Json{{"dataset", datasetJson(dataset, true)}};
    return st;
}

Status TrainingService::putDatasetFile(const std::string& name, const std::string& path,
                                       const std::string& bytes, std::string* reason) {
    std::shared_ptr<DatasetStore> store;
    const Status st = datasets(&store, reason);
    if (!st.ok()) return st;
    if (freeBytes(store->dir()) < options_.keep_free_bytes + bytes.size()) {
        *reason = "disk_full";
        return Status(StatusCode::kFailedPrecondition,
                      "not enough free disk space for the training images");
    }
    return store->putFile(name, path, bytes, reason);
}

Status TrainingService::deleteDataset(const std::string& name, bool* removed, std::string* reason) {
    *removed = false;
    std::shared_ptr<DatasetStore> store;
    const Status st = datasets(&store, reason);
    return st.ok() ? store->remove(name, removed) : st;
}

}  // namespace station
}  // namespace oi
