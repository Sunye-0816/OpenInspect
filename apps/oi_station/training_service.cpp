// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "training_service.h"

#include <filesystem>
#include <system_error>
#include <utility>

#include "config_files.h"
#include "named_dirs.h"
#include "training_requests.h"

namespace oi {
namespace station {
namespace {

namespace fs = std::filesystem;

constexpr char kStateFile[] = "training.json";
constexpr char kDefaultDir[] = "training";
constexpr char kDatasetsDir[] = "datasets";
constexpr char kWeightsDir[] = "weights";
constexpr char kJobsDir[] = "jobs";
constexpr std::uint64_t kMiB = std::uint64_t{1} << 20;
// 任务大约要用多少磁盘：不知道多大的权重；转换；训练（检查点和准备好的图片另算）。
constexpr std::uint64_t kUnknownWeightBytes = 600 * kMiB;
constexpr std::uint64_t kConvertBytes = 2048 * kMiB;
constexpr std::uint64_t kTrainBytes = 3072 * kMiB;

std::string stringOr(const Json& j, const char* name, const std::string& missing) {
    return j.contains(name) && j[name].is_string() ? j[name].get<std::string>() : missing;
}

Json fieldOr(const Json& j, const char* name, bool (Json::*is_type)() const noexcept,
             Json missing) {
    return j.contains(name) && (j[name].*is_type)() ? j[name] : missing;
}

fs::path weightPath(const std::string& training_dir, const WeightAsset& asset) {
    return fs::u8path(training_dir) / kWeightsDir / fs::u8path(asset.file);
}

bool weightReady(const std::string& training_dir, const WeightAsset& asset) {
    std::error_code ec;
    return fs::is_regular_file(weightPath(training_dir, asset), ec);
}

Status unavailable(std::string* reason) {
    *reason = "training_unavailable";
    return Status(StatusCode::kFailedPrecondition,
                  "model training is not installed on this computer");
}

Status jobRunning(std::string* reason) {
    *reason = "job_running";
    return Status(StatusCode::kFailedPrecondition, "a training job is using this");
}

JobRunnerOptions jobOptions(const TrainingServiceOptions& options) {
    JobRunnerOptions j;
    j.on_change = options.on_job;
    j.clock = options.clock;
    return j;
}

bool isChecking(const Json& job, const std::string& dataset) {
    return job.is_object() && job["kind"] == "check_dataset" &&
           job["request"]["dataset"] == dataset;
}

// 检测运行时不能跑的任务。
bool isExclusive(const std::string& kind) { return kind == "train" || kind == "convert"; }

}  // namespace

TrainingEnvironment readTrainingEnvironment(const std::string& data_dir,
                                            const std::string& software_version) {
    TrainingEnvironment env;
    env.state = "unavailable";
    env.source = nullptr;
    env.proxy = nullptr;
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
    env.proxy = fieldOr(json, "proxy", &Json::is_string, nullptr);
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

TrainingService::TrainingService(TrainingServiceOptions options)
    : options_(std::move(options)), jobs_(jobOptions(options_)) {}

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

Status TrainingService::datasets(std::shared_ptr<DatasetStore>* out, std::string* reason,
                                 TrainingEnvironment* env_out) {
    reason->clear();
    TrainingEnvironment env = readTrainingEnvironment(options_.data_dir, options_.software_version);
    // 要更新、要重装的时候，数据集还在，照样能看能放。
    if (env.python.empty()) return unavailable(reason);
    std::lock_guard<std::mutex> lock(mutex_);
    if (datasets_ == nullptr || dir_ != env.dir) {
        dir_ = env.dir;
        datasets_ = std::make_shared<DatasetStore>((fs::u8path(dir_) / kDatasetsDir).u8string());
        jobs_.open((fs::u8path(dir_) / kJobsDir).u8string());
    }
    *out = datasets_;
    if (env_out != nullptr) *env_out = std::move(env);
    return Status::Ok();
}

JobRunner& TrainingService::jobs() {
    std::shared_ptr<DatasetStore> store;
    std::string reason;
    datasets(&store, &reason);  // 训练目录刚装好、换过时打开它的任务记录
    return jobs_;
}

bool TrainingService::blocksRun() const {
    const Json job = jobs_.current();
    return job.is_object() && isExclusive(job["kind"].get<std::string>());
}

Status TrainingService::checkUnused(const std::string& dataset, std::string* reason) const {
    const Json job = jobs_.current();
    if (!job.is_object()) return Status::Ok();
    const Json& request = job["request"];
    const bool used = (request.contains("dataset") && request["dataset"] == dataset) ||
                      (request.contains("options") && request["options"].contains("val_dataset") &&
                       request["options"]["val_dataset"] == dataset);
    return used ? jobRunning(reason) : Status::Ok();
}

Status TrainingService::listDatasets(Json* out, std::string* reason) {
    std::shared_ptr<DatasetStore> store;
    const Status st = datasets(&store, reason);
    if (!st.ok()) return st;
    Json list = Json::array();
    for (auto& dataset : store->list()) {
        if (isChecking(jobs_.current(), dataset.name)) dataset.state = "checking";
        list.push_back(datasetJson(dataset, false));
    }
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
    if (isChecking(jobs_.current(), name)) dataset.state = "checking";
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
    std::shared_lock<std::shared_mutex> active(activity_);
    std::shared_ptr<DatasetStore> store;
    Status st = datasets(&store, reason);
    if (st.ok()) st = checkUnused(name, reason);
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
    std::shared_lock<std::shared_mutex> active(activity_);
    std::shared_ptr<DatasetStore> store;
    Status st = datasets(&store, reason);
    if (st.ok()) st = checkUnused(name, reason);
    return st.ok() ? store->remove(name, removed) : st;
}

Status TrainingService::listWeights(Json* out, std::string* reason) {
    std::shared_ptr<DatasetStore> store;
    TrainingEnvironment env;
    const Status st = datasets(&store, reason, &env);
    if (!st.ok()) return st;
    Json list = Json::array();
    for (const auto& asset : weightAssets()) {
        list.push_back(weightJson(asset, weightReady(env.dir, asset)));
    }
    *out = Json{{"weights", std::move(list)}};
    return st;
}

Status TrainingService::deleteWeights(const std::string& id, std::string* reason) {
    std::shared_lock<std::shared_mutex> active(activity_);
    std::shared_ptr<DatasetStore> store;
    TrainingEnvironment env;
    const Status st = datasets(&store, reason, &env);
    if (!st.ok()) return st;
    const WeightAsset* asset = findWeightAsset(id);
    if (asset == nullptr) return Status(StatusCode::kNotFound, "unknown weights " + id);
    const Json job = jobs_.current();
    if (job.is_object() && job["kind"] != "check_dataset") return jobRunning(reason);
    std::error_code ec;
    fs::remove(weightPath(env.dir, *asset), ec);
    return ec ? Status(StatusCode::kInternal, "cannot delete " + asset->file + ": " + ec.message())
              : Status::Ok();
}

Status TrainingService::startJob(const Json& body, const std::string& user, bool station_running,
                                 Json* job, std::string* reason) {
    JobStart start;
    Status st = parseJobRequest(body, &start.request, reason);
    if (!st.ok()) return st;
    const std::string kind = start.request["kind"].get<std::string>();
    std::unique_lock<std::shared_mutex> active(activity_);
    std::shared_ptr<DatasetStore> store;
    TrainingEnvironment env;
    st = datasets(&store, reason, &env);
    if (!st.ok()) return st;
    if (env.state != "ready") {
        *reason = "training_unavailable";
        return Status(StatusCode::kFailedPrecondition, "the training environment is " + env.state);
    }
    if (!jobs_.current().is_null()) {
        *reason = "job_running";
        return Status(StatusCode::kFailedPrecondition, "another training job is running");
    }
    if (station_running && isExclusive(kind)) {
        *reason = "running";
        return Status(StatusCode::kFailedPrecondition, "stop the run before starting this job");
    }
    start.python = env.python;
    start.started_by = user;
    start.low_priority = !isExclusive(kind);
    std::uint64_t need_bytes = 64 * kMiB;
    if (kind == "check_dataset") {
        st = prepareCheck(*store, &start, reason);
    } else if (kind == "fetch_weights") {
        st = prepareWeights(env, &start, &need_bytes, reason);
    } else if (kind == "convert") {
        need_bytes = kConvertBytes;
        st = prepareConvert(env, &start, reason);
    } else {
        st = prepareTrain(env, *store, &start, &need_bytes, reason);
    }
    if (!st.ok()) return st;
    if (freeBytes(env.dir) < options_.keep_free_bytes + need_bytes) {
        *reason = "disk_full";
        return Status(StatusCode::kFailedPrecondition, "this job needs about " +
                                                           std::to_string(need_bytes / kMiB) +
                                                           " MiB of free disk space in " + env.dir);
    }
    return jobs_.start(std::move(start), job, reason);
}

Status TrainingService::prepareCheck(DatasetStore& store, JobStart* start, std::string* reason) {
    const std::string name = start->request["dataset"].get<std::string>();
    DatasetInfo dataset;
    if (!store.find(name, &dataset)) {
        *reason = "dataset_not_found";
        return Status(StatusCode::kNotFound, "no dataset named '" + name + "'");
    }
    start->worker["dataset"] = {
        {"name", name}, {"kind", dataset.kind}, {"files", dataset.dir + "/files"}};
    // 训练目录在任务跑的时候不会换，store 由 TrainingService 留着。
    start->publish = [this, name, fingerprint = dataset.fingerprint](const std::string& out_dir,
                                                                     Json* result, std::string*) {
        const Json& r = *result;
        if (!r.contains("ok") || !r["ok"].is_boolean() || !r.contains("summary") ||
            !r.contains("problem_count") || !r.contains("problems") || !r["problems"].is_array()) {
            return Status(StatusCode::kInternal, "the training program returned no check result");
        }
        const Json check = {{"summary", r["summary"]},
                            {"problem_count", r["problem_count"]},
                            {"problems", r["problems"]}};
        std::shared_ptr<DatasetStore> current;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            current = datasets_;
        }
        const Status st = current->saveCheck(name, fingerprint, r["ok"].get<bool>(), check,
                                             (fs::u8path(out_dir) / "coco").u8string());
        *result = {{"dataset", name}};
        return st;
    };
    return Status::Ok();
}

Status TrainingService::prepareWeights(const TrainingEnvironment& env, JobStart* start,
                                       std::uint64_t* need_bytes, std::string* reason) {
    const WeightAsset* asset = findWeightAsset(start->request["weights"].get<std::string>());
    Json worker = {{"url", asset->url},
                   {"file", asset->file},
                   {"size_bytes", asset->size_bytes == 0 ? Json() : Json(asset->size_bytes)},
                   {"algorithm", asset->algorithm},
                   {"digest", asset->digest}};
    start->worker["weights"] = std::move(worker);
    start->worker["source"] = env.source;
    start->worker["proxy"] = env.proxy;
    *need_bytes = asset->size_bytes == 0 ? kUnknownWeightBytes : asset->size_bytes;
    std::string upload_id;
    if (start->request.contains("upload")) {
        upload_id = start->request["upload"].get<std::string>();
        Upload upload;
        if (!options_.uploads->find(upload_id, &upload)) {
            *reason = "upload_not_found";
            return Status(StatusCode::kNotFound, "the upload is not kept, upload the file again");
        }
        start->worker["upload"] = upload.path;
        *need_bytes = upload.size_bytes;
    }
    start->publish = [this, asset, upload_id, target = weightPath(env.dir, *asset)](
                         const std::string& out_dir, Json* result, std::string*) {
        std::error_code ec;
        fs::create_directories(target.parent_path(), ec);
        if (!ec) renameWithRetry(fs::u8path(out_dir) / fs::u8path(asset->file), target, ec);
        if (ec) {
            return Status(StatusCode::kInternal,
                          "cannot write " + target.u8string() + ": " + ec.message());
        }
        if (!upload_id.empty()) options_.uploads->remove(upload_id);
        *result = {{"weights", asset->id}};
        return Status::Ok();
    };
    return Status::Ok();
}

Status TrainingService::checkNewModel(const std::string& name, std::string* reason) const {
    ModelInfo existing;
    if (!options_.models->find(name, &existing)) return Status::Ok();
    *reason = "model_exists";
    return Status(StatusCode::kAlreadyExists, "a model named '" + name + "' already exists");
}

Status TrainingService::prepareConvert(const TrainingEnvironment& env, JobStart* start,
                                       std::string* reason) {
    const Json& request = start->request;
    const std::string name = request["model"].get<std::string>();
    const Status st = checkNewModel(name, reason);
    if (!st.ok()) return st;
    Json& worker = start->worker;
    worker["name"] = name;
    worker["variant"] = request["variant"];
    std::string upload_id;
    if (request.contains("upload")) {
        upload_id = request["upload"].get<std::string>();
        Upload upload;
        if (!options_.uploads->find(upload_id, &upload)) {
            *reason = "upload_not_found";
            return Status(StatusCode::kNotFound, "the upload is not kept, upload the file again");
        }
        worker["checkpoint"] = upload.path;
        worker["license"] = request["license"];
        worker["source"] = request["source"];
    } else {
        const WeightAsset* asset = findWeightAsset(request["weights"].get<std::string>());
        if (!weightReady(env.dir, *asset)) {
            *reason = "weights_missing";
            return Status(StatusCode::kFailedPrecondition, "download " + asset->id + " first");
        }
        worker["checkpoint"] = weightPath(env.dir, *asset).u8string();
        worker["license"] = asset->license;
        worker["source"] = asset->page;
    }
    // 传上来的其实是官方权重时，由训练程序按校验值认出来。
    worker["accept_evaluation_only"] = request["accept_evaluation_only"];
    start->publish = [this, name, upload_id, user = start->started_by](const std::string& out_dir,
                                                                       Json* result, std::string*) {
        const Status published = publishModel(out_dir, name, user, result);
        if (published.ok() && !upload_id.empty()) options_.uploads->remove(upload_id);
        return published;
    };
    return Status::Ok();
}

Status TrainingService::trainingDataset(DatasetStore& store, const std::string& name,
                                        const std::string& task, Json* worker,
                                        std::uint64_t* size_bytes, std::string* reason) {
    DatasetInfo dataset;
    if (!store.find(name, &dataset)) {
        *reason = "dataset_not_found";
        return Status(StatusCode::kNotFound, "no dataset named '" + name + "'");
    }
    const auto mismatch = [&](const std::string& why) {
        *reason = "dataset_mismatch";
        return Status(StatusCode::kInvalidArgument, "the dataset '" + name + "' " + why);
    };
    if ((dataset.kind == "good_defect") != (task == "anomaly")) {
        return mismatch("holds " + dataset.kind + " images, which do not fit the task " + task);
    }
    if (dataset.state != "ready") {
        *reason = "dataset_not_ready";
        return Status(StatusCode::kFailedPrecondition,
                      "check the dataset '" + name + "' first, it is " + dataset.state);
    }
    const Json& summary = dataset.check["summary"];
    if (task == "segment" && !(summary.is_object() && summary.contains("has_polygons") &&
                               summary["has_polygons"] == true)) {
        return mismatch("has no polygons, which the task segment needs");
    }
    *worker = {{"name", name}, {"files", dataset.dir + "/files"}, {"coco", dataset.dir + "/coco"}};
    *size_bytes += dataset.size_bytes;
    return Status::Ok();
}

Status TrainingService::prepareTrain(const TrainingEnvironment& env, DatasetStore& store,
                                     JobStart* start, std::uint64_t* need_bytes,
                                     std::string* reason) {
    Json& request = start->request;
    Json& worker = start->worker;
    const std::string name = request["model"].get<std::string>();
    const std::string task = request["task"].get<std::string>();
    Status st = checkNewModel(name, reason);
    if (!st.ok()) return st;
    worker["name"] = name;
    worker["task"] = task;
    worker["variant"] = request["variant"];

    *need_bytes = kTrainBytes;
    st = trainingDataset(store, request["dataset"].get<std::string>(), task, &worker["dataset"],
                         need_bytes, reason);
    if (!st.ok()) return st;
    worker["val_dataset"] = nullptr;
    if (request["options"].contains("val_dataset") &&
        request["options"]["val_dataset"].is_string()) {
        st = trainingDataset(store, request["options"]["val_dataset"].get<std::string>(), task,
                             &worker["val_dataset"], need_bytes, reason);
        if (!st.ok()) return st;
    }

    std::string license = "Apache-2.0";
    if (request.contains("init") && request["init"].contains("weights")) {
        const WeightAsset* asset = findWeightAsset(request["init"]["weights"].get<std::string>());
        if (!weightReady(env.dir, *asset)) {
            *reason = "weights_missing";
            return Status(StatusCode::kFailedPrecondition, "download " + asset->id + " first");
        }
        worker["init"] = {{"weights", weightPath(env.dir, *asset).u8string()}};
    } else if (request.contains("init")) {
        const std::string from = request["init"]["model"].get<std::string>();
        ModelInfo model;
        if (!options_.models->find(from, &model)) {
            *reason = "model_not_found";
            return Status(StatusCode::kNotFound, "no model named '" + from + "'");
        }
        const std::string architecture = "rf-detr-" + request["variant"].get<std::string>();
        if (!model.can_continue || !model.meta.is_object() ||
            stringOr(model.meta, "architecture", "") != architecture) {
            *reason = "cannot_continue";
            return Status(StatusCode::kInvalidArgument,
                          "training cannot continue from '" + from +
                              "': it needs a checkpoint of the same size (" + architecture + ")");
        }
        license = stringOr(model.meta, "license", license);
        worker["init"] = {{"checkpoint", model.dir + "/checkpoint.pth"}};
    }
    if (request["license"] == "") request["license"] = license;
    if (request["source"] == "") request["source"] = nullptr;
    worker["license"] = request["license"];
    worker["source"] = request["source"];
    worker["options"] = request["options"];
    start->publish = [this, name, user = start->started_by](const std::string& out_dir,
                                                            Json* result, std::string*) {
        return publishModel(out_dir, name, user, result);
    };
    return Status::Ok();
}

Status TrainingService::publishModel(const std::string& out_dir, const std::string& name,
                                     const std::string& user, Json* result) {
    std::map<std::string, std::string> files;
    for (const char* file : {"model.onnx", "model.json", "train_report.json", "checkpoint.pth"}) {
        const fs::path path = fs::u8path(out_dir) / file;
        std::error_code ec;
        if (fs::is_regular_file(path, ec)) files[file] = path.u8string();
    }
    if (files.count("model.onnx") == 0 || files.count("model.json") == 0) {
        return Status(StatusCode::kInternal, "the training program wrote no model");
    }
    // 训练的时候别人用了这个名字：换个名字放进去，不白训练。
    std::string published = name;
    ModelInfo model;
    std::string reason;
    Status st = options_.models->import(published, files, &model, &reason);
    for (int n = 2; st.code() == StatusCode::kAlreadyExists && n < 100; ++n) {
        published = name + "-" + std::to_string(n);
        st = options_.models->import(published, files, &model, &reason);
    }
    if (!st.ok()) return st;
    *result = {{"model", published}};
    if (options_.on_model_added) options_.on_model_added(published, user);
    return st;
}

}  // namespace station
}  // namespace oi
