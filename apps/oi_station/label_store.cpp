// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "label_store.h"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <system_error>
#include <utility>

namespace oi {
namespace station {
namespace {

namespace fs = std::filesystem;

fs::path filesDir(const DatasetInfo& info) { return fs::u8path(info.dir) / "files"; }

// 界面里标过以后，标注只在一个文件里，看它就够了，不用每次把几万张图数一遍。
std::string labelsStamp(const DatasetInfo& info) {
    const fs::path path = filesDir(info) / DatasetStore::kLabelsFile;
    std::error_code ec;
    const std::uintmax_t size = fs::file_size(path, ec);
    if (ec) return "none";
    const auto time =
        static_cast<std::int64_t>(fs::last_write_time(path, ec).time_since_epoch().count());
    return std::to_string(size) + "-" + std::to_string(time);
}

bool hasImage(const DatasetInfo& info, const std::string& path) {
    std::error_code ec;
    return isDatasetImage(info.kind, path) &&
           fs::is_regular_file(filesDir(info) / fs::u8path(path), ec);
}

Status noImage(const std::string& path, std::string* reason) {
    *reason = "file_not_found";
    return Status(StatusCode::kNotFound, "no such image in the dataset: " + path);
}

Status changed(const std::string& what, std::string* reason) {
    *reason = "revision_mismatch";
    return Status(StatusCode::kFailedPrecondition,
                  what + " were changed after you read them; read them again");
}

Status notReady(const std::string& message, std::string* reason) {
    *reason = "dataset_not_ready";
    return Status(StatusCode::kFailedPrecondition, message);
}

}  // namespace

Status LabelStore::read(const DatasetInfo& info, LabelDocument* out, std::string* reason) const {
    std::string text;
    bool own = false;
    Status st = readWholeFile(filesDir(info) / DatasetStore::kLabelsFile, &text);
    if (st.ok()) {
        st = LabelDocument::fromCoco(text, out, &own);
        if (own) return st.ok() ? st : notReady("annotations.json: " + st.message(), reason);
    } else if (st.code() != StatusCode::kNotFound) {
        return st;
    }
    if (!info.has_labels) {
        *out = LabelDocument();
        return Status::Ok();
    }
    // 别的格式的标注：检查通过时训练程序转好了一份。
    if (info.state != "ready") {
        return notReady("check the dataset '" + info.name + "' first, it is " + info.state, reason);
    }
    st = readWholeFile(fs::u8path(info.dir) / "coco" / "annotations.json", &text);
    if (st.ok()) st = LabelDocument::fromCoco(text, out, &own);
    if (st.ok()) return st;
    return notReady("cannot use the checked labels, check the dataset again: " + st.message(),
                    reason);
}

Status LabelStore::load(const std::string& dataset, DatasetInfo* info, std::string* reason) {
    reason->clear();
    if (!datasets_->peek(dataset, info)) {
        *reason = "dataset_not_found";
        return Status(StatusCode::kNotFound, "no such dataset: " + dataset);
    }
    if (info->kind != "labeled") {
        *reason = "dataset_mismatch";
        return Status(StatusCode::kInvalidArgument,
                      "the dataset '" + dataset + "' holds " + info->kind + " images");
    }
    const bool labeled_here = info->labeled_here;
    if (!labeled_here) datasets_->find(dataset, info);
    const std::string stamp = labeled_here ? labelsStamp(*info) : "files " + info->fingerprint;
    auto it = std::find_if(cache_.begin(), cache_.end(),
                           [&](const Entry& entry) { return entry.dataset == dataset; });
    if (it != cache_.end() && it->stamp == stamp) {
        cache_.splice(cache_.begin(), cache_, it);
        return Status::Ok();
    }
    if (it != cache_.end()) cache_.erase(it);
    if (labeled_here) datasets_->find(dataset, info);
    Entry entry{dataset, stamp, {}};
    const Status st = read(*info, &entry.document, reason);
    if (!st.ok()) return st;
    cache_.push_front(std::move(entry));
    if (cache_.size() > kMaxCached) cache_.pop_back();
    return st;
}

Status LabelStore::save() {
    Entry& entry = cache_.front();
    const Status st = datasets_->saveLabels(entry.dataset, entry.document.toCoco());
    DatasetInfo info;
    if (st.ok() && datasets_->peek(entry.dataset, &info)) {
        entry.stamp = labelsStamp(info);
    } else {
        cache_.pop_front();
    }
    return st;
}

Status LabelStore::images(const std::string& dataset, Json* out, std::string* reason) {
    std::lock_guard<std::mutex> lock(mutex_);
    DatasetInfo info;
    const Status st = load(dataset, &info, reason);
    if (!st.ok()) return st;
    const LabelDocument& document = cache_.front().document;
    const std::vector<std::string> paths = datasets_->images(info);
    Json images = Json::array();
    const auto add = [&](const std::string& path, const char* state, std::size_t objects) {
        images.push_back({{"path", path}, {"state", state}, {"objects", objects}});
    };
    // 两边都按路径排好了，一起往后走。
    auto labeled = document.images().begin();
    const auto end = document.images().end();
    const auto addMissing = [&](const std::string* before) {
        for (; labeled != end && (before == nullptr || labeled->first < *before); ++labeled) {
            add(labeled->first, "missing", labeled->second.labels.objects.size());
        }
    };
    for (const std::string& path : paths) {
        addMissing(&path);
        if (labeled != end && labeled->first == path) {
            add(path, "labeled", labeled->second.labels.objects.size());
            ++labeled;
        } else {
            add(path, "unlabeled", 0);
        }
    }
    addMissing(nullptr);
    *out = {{"revision", document.classesRevision()},
            {"classes", document.classesJson()},
            {"images", std::move(images)}};
    return st;
}

Status LabelStore::labels(const std::string& dataset, const std::string& path, Json* out,
                          std::string* reason) {
    std::lock_guard<std::mutex> lock(mutex_);
    DatasetInfo info;
    const Status st = load(dataset, &info, reason);
    if (!st.ok()) return st;
    if (!hasImage(info, path)) return noImage(path, reason);
    const LabelDocument& document = cache_.front().document;
    const LabelDocument::Image* image = document.find(path);
    Json j;
    j["path"] = path;
    j["state"] = image != nullptr ? "labeled" : "unlabeled";
    j["revision"] = document.revision(path);
    j["width"] = image != nullptr ? Json(image->labels.width) : Json();
    j["height"] = image != nullptr ? Json(image->labels.height) : Json();
    j["objects"] = image != nullptr ? objectsJson(image->labels) : Json::array();
    for (Json& object : j["objects"]) object["score"] = nullptr;
    *out = std::move(j);
    return st;
}

Status LabelStore::putLabels(const std::string& dataset, const std::string& path,
                             const std::string& revision, const Json& body, Json* out,
                             int* bad_object, std::string* reason) {
    *bad_object = -1;
    std::lock_guard<std::mutex> lock(mutex_);
    DatasetInfo info;
    Status st = load(dataset, &info, reason);
    if (!st.ok()) return st;
    if (!hasImage(info, path)) return noImage(path, reason);
    LabelDocument& document = cache_.front().document;
    if (revision != document.revision(path)) return changed("the labels of this image", reason);
    ImageLabels labels;
    st = document.parseLabels(body, &labels, bad_object);
    if (!st.ok()) {
        *reason = "bad_labels";
        return st;
    }
    document.set(path, std::move(labels));
    const std::string saved = document.revision(path);
    st = save();
    if (st.ok()) *out = Json{{"revision", saved}};
    return st;
}

Status LabelStore::clearLabels(const std::string& dataset, const std::string& path,
                               std::string* reason) {
    std::lock_guard<std::mutex> lock(mutex_);
    DatasetInfo info;
    const Status st = load(dataset, &info, reason);
    if (!st.ok() || cache_.front().document.find(path) == nullptr) return st;
    cache_.front().document.clear(path);
    return save();
}

Status LabelStore::putClasses(const std::string& dataset, const std::string& revision,
                              const Json& body, Json* out, Json* changes, std::string* reason) {
    std::lock_guard<std::mutex> lock(mutex_);
    DatasetInfo info;
    Status st = load(dataset, &info, reason);
    if (!st.ok()) return st;
    LabelDocument& document = cache_.front().document;
    if (revision != document.classesRevision()) return changed("the classes", reason);
    st = document.replaceClasses(body, changes, reason);
    if (!st.ok()) return st;
    Json result = {{"revision", document.classesRevision()}, {"classes", document.classesJson()}};
    st = save();
    if (st.ok()) *out = std::move(result);
    return st;
}

}  // namespace station
}  // namespace oi
