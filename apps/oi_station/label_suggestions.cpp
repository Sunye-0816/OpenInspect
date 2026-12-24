// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "label_suggestions.h"

#include <algorithm>
#include <utility>

#include "dataset_store.h"

namespace oi {
namespace station {
namespace {

Status invalid(const std::string& message) { return Status(StatusCode::kInvalidArgument, message); }

}  // namespace

const LabelSuggestions::Image* LabelSuggestions::find(const std::string& path) const {
    const auto it = images_.find(path);
    return it == images_.end() || it->second.labels.objects.empty() ? nullptr : &it->second;
}

std::string LabelSuggestions::toJson() const {
    Json images = Json::array();
    for (const auto& entry : images_) {
        images.push_back({{"path", entry.first},
                          {"width", entry.second.labels.width},
                          {"height", entry.second.labels.height},
                          {"objects", suggestedObjectsJson(entry.second)}});
    }
    const Json json = {{"images", std::move(images)}};
    return dumpJson(json) + "\n";
}

Status LabelSuggestions::fromJson(const std::string& text, const LabelDocument& document,
                                  LabelSuggestions* out) {
    const Json json = Json::parse(text, nullptr, false);
    if (!json.is_object() || !json.contains("images") || !json["images"].is_array()) {
        return invalid("no list of images");
    }
    const auto removed = [&](const Json& object) {
        const std::vector<LabelClass>& classes = document.classes();
        return object.is_object() && object.contains("class_id") &&
               object["class_id"].is_number_integer() &&
               std::none_of(classes.begin(), classes.end(),
                            [&](const LabelClass& c) { return object["class_id"] == c.id; });
    };
    LabelSuggestions suggestions;
    for (Json image : json["images"]) {
        if (!image.is_object() || !image.contains("path") || !image["path"].is_string() ||
            !image.contains("objects") || !image["objects"].is_array()) {
            return invalid("an image needs a path and objects");
        }
        const std::string path = image["path"].get<std::string>();
        if (!isDatasetImage("labeled", path)) return invalid("bad image path: " + path);
        Json& objects = image["objects"];
        objects.erase(std::remove_if(objects.begin(), objects.end(), removed), objects.end());
        Image parsed;
        int bad = -1;
        const Status st = document.parseLabels(image, &parsed.labels, &bad);
        if (!st.ok()) return invalid(path + ": " + st.message());
        for (const Json& object : objects) {
            if (!object.contains("score") || !object["score"].is_number()) {
                return invalid(path + ": an object needs a score");
            }
            parsed.scores.push_back(object["score"].get<double>());
        }
        suggestions.images_[path] = std::move(parsed);
    }
    *out = std::move(suggestions);
    return Status::Ok();
}

Json suggestedObjectsJson(const LabelSuggestions::Image& image) {
    Json list = objectsJson(image.labels);
    for (std::size_t i = 0; i < list.size(); ++i) list[i]["score"] = image.scores[i];
    return list;
}

}  // namespace station
}  // namespace oi
