// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "training_requests.h"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <initializer_list>
#include <limits>
#include <utility>
#include <vector>

#include "config_files.h"
#include "entry_name.h"
#include "training_setup.h"
#include "training_weights.h"
#include "utf8_text.h"

namespace oi {
namespace station {
namespace {

constexpr std::size_t kMaxTextBytes = 500;
constexpr std::size_t kMaxPoints = 50;
constexpr std::size_t kMaxExamples = 20;
constexpr std::size_t kMaxPrompts = 20;
constexpr std::size_t kMaxPromptChars = 100;

bool contains(const std::vector<std::string>& all, const std::string& value) {
    return std::find(all.begin(), all.end(), value) != all.end();
}

// 一边读字段一边记第一个错误，最后一起看。
class Reader {
public:
    Reader(const Json& body, std::string* reason) : body_(body), reason_(reason) {}

    void fail(const std::string& message, const std::string& reason = "") {
        if (!status_.ok()) return;
        status_ = Status(StatusCode::kInvalidArgument, message);
        *reason_ = reason;
    }
    const Status& status() const { return status_; }

    bool has(const char* name) const { return body_.contains(name) && !body_[name].is_null(); }

    std::string text(const char* name, bool required) {
        if (!has(name)) {
            if (required) fail(std::string(name) + " is required");
            return "";
        }
        const Json& value = body_[name];
        if (!value.is_string() || value.get_ref<const std::string&>().empty() ||
            value.get_ref<const std::string&>().size() > kMaxTextBytes ||
            !isValidUtf8(value.get_ref<const std::string&>())) {
            fail(std::string(name) + " must be a non-empty text of at most " +
                 std::to_string(kMaxTextBytes) + " bytes");
            return "";
        }
        return value.get<std::string>();
    }
    std::string choice(const char* name, const std::vector<std::string>& allowed) {
        const std::string value = text(name, true);
        if (status_.ok() && !contains(allowed, value)) {
            fail(std::string(name) + " \"" + value + "\" is not supported here");
        }
        return value;
    }
    bool flag(const char* name) {
        if (!has(name)) return false;
        if (!body_[name].is_boolean()) fail(std::string(name) + " must be true or false");
        return body_[name] == true;
    }
    // 新模型的名字。
    std::string modelName() {
        const std::string name = text("model", true);
        if (status_.ok() && !isValidEntryName(name)) {
            fail("not a valid model name: " + name, "bad_name");
        }
        return name;
    }

private:
    const Json& body_;
    std::string* reason_;
    Status status_;
};

// 训练的选项：没写的填默认值 missing，写了的查范围。
void addInteger(const Json& options, const char* name, std::int64_t missing, std::int64_t min,
                std::int64_t max, Json* out, Reader* reader) {
    if (!options.contains(name)) {
        (*out)[name] = missing;
        return;
    }
    const Json& value = options[name];
    // 太大的无符号数换成有符号的会变成负数，范围检查一样挡得住。
    const std::int64_t number = value.is_number_integer() ? value.get<std::int64_t>() : min - 1;
    if (!value.is_number_integer() || number < min || number > max) {
        reader->fail(std::string("options.") + name + " must be an integer from " +
                     std::to_string(min) + " to " + std::to_string(max));
        return;
    }
    (*out)[name] = number;
}

// 大于 0、小于 max。
void addFraction(const Json& options, const char* name, double missing, double max, Json* out,
                 Reader* reader) {
    if (!options.contains(name)) {
        (*out)[name] = missing;
        return;
    }
    const Json& value = options[name];
    if (!value.is_number() || !(value.get<double>() > 0.0) || !(value.get<double>() < max)) {
        reader->fail(std::string("options.") + name + " must be a number between 0 and " +
                     std::to_string(static_cast<int>(max)));
        return;
    }
    (*out)[name] = value;
}

Json parseOptions(const Json& body, bool anomaly, const std::string& variant, Reader* reader) {
    const Json options = reader->has("options") ? body["options"] : Json::object();
    if (!options.is_object()) {
        reader->fail("options must be an object");
        return Json::object();
    }
    const bool patchcore = anomaly && variant == "patchcore-small";
    const std::vector<std::string> known =
        patchcore ? std::vector<std::string>{"size", "batch_size", "seed", "device"}
        : anomaly ? std::vector<std::string>{"max_steps", "size", "batch_size",
                                             "val_ratio", "seed", "device"}
                  : std::vector<std::string>{"epochs",    "batch_size",  "lr",   "flip",
                                             "val_ratio", "val_dataset", "seed", "device"};
    for (const auto& item : options.items()) {
        if (!contains(known, item.key())) {
            reader->fail("options." + item.key() + " is not supported for " +
                         (patchcore ? "variant " + variant : "this task"));
        }
    }
    Json out;
    if (anomaly) {
        if (!patchcore) addInteger(options, "max_steps", 5000, 1, 1000000, &out, reader);
        addInteger(options, "size", 392, 112, 1008, &out, reader);
        if (reader->status().ok() && out["size"].get<int>() % 14 != 0) {
            reader->fail("options.size must be a multiple of 14");
        }
    } else {
        addInteger(options, "epochs", 100, 1, 10000, &out, reader);
    }
    addInteger(options, "batch_size", 8, 1, 256, &out, reader);
    if (!anomaly) {
        addFraction(options, "lr", 0.0001, 1.0, &out, reader);
        out["flip"] = options.contains("flip") ? options["flip"] : Json(true);
        if (!out["flip"].is_boolean()) reader->fail("options.flip must be true or false");
    }
    if (!patchcore) addFraction(options, "val_ratio", 0.2, 1.0, &out, reader);
    if (!anomaly) {
        out["val_dataset"] = options.contains("val_dataset") ? options["val_dataset"] : Json();
        if (!out["val_dataset"].is_null() && !out["val_dataset"].is_string()) {
            reader->fail("options.val_dataset must be the name of a dataset");
        }
    }
    addInteger(options, "seed", 0, 0, std::numeric_limits<std::int32_t>::max(), &out, reader);
    out["device"] = options.contains("device") ? options["device"] : Json("auto");
    if (!out["device"].is_string() ||
        !contains({"auto", "cpu", "cuda", "mps"}, out["device"].get<std::string>())) {
        reader->fail("options.device must be auto, cpu, cuda or mps");
    }
    return out;
}

Json parseTrain(const Json& body, Reader* reader) {
    Json out;
    out["model"] = reader->modelName();
    const std::string task = reader->choice("task", {"detect", "segment", "anomaly"});
    const bool anomaly = task == "anomaly";
    out["task"] = task;
    const std::string variant = reader->choice("variant", anomaly             ? anomalyVariants()
                                                          : task == "segment" ? segmentVariants()
                                                                              : detectVariants());
    out["variant"] = variant;
    out["dataset"] = reader->text("dataset", true);
    if (anomaly) {
        if (reader->has("init")) reader->fail("init is not supported for this task");
    } else {
        const Json init = reader->has("init") ? body["init"] : Json();
        const bool valid = init.is_object() && init.size() == 1 &&
                           (init.contains("weights") || init.contains("model")) &&
                           init.begin().value().is_string();
        if (!valid) reader->fail("init must be {\"weights\": \"...\"} or {\"model\": \"...\"}");
        out["init"] = init;
    }
    out["options"] = parseOptions(body, anomaly, variant, reader);
    // license 的默认值要看是不是接着别的模型训练，由 TrainingService 填。
    out["license"] = reader->text("license", false);
    out["source"] = reader->text("source", false);
    return out;
}

Json parseConvert(Reader* reader) {
    Json out;
    out["model"] = reader->modelName();
    std::vector<std::string> variants = convertDetectVariants();
    variants.insert(variants.end(), segmentVariants().begin(), segmentVariants().end());
    out["variant"] = reader->choice("variant", variants);
    const bool own = reader->has("upload");
    if (own == reader->has("weights")) reader->fail("give either weights or upload");
    if (own) {
        out["upload"] = reader->text("upload", true);
        out["license"] = reader->text("license", true);
        out["source"] = reader->text("source", true);
    } else {
        out["weights"] = reader->text("weights", true);
    }
    out["accept_evaluation_only"] = reader->flag("accept_evaluation_only");
    return out;
}

// 只能用来开发测试的权重，要用户在界面上确认过。
void checkWeights(const Json& request, const std::string& use, Reader* reader) {
    if (!reader->status().ok() || !request.contains("weights")) return;
    const WeightAsset* asset = findWeightAsset(request["weights"].get<std::string>());
    if (asset == nullptr) {
        reader->fail("unknown weights " + request["weights"].get<std::string>());
    } else if (!use.empty() && asset->use != use) {
        reader->fail("the weights " + asset->id + " cannot be used for this");
    } else if (request.contains("variant") && request["variant"] != asset->variant) {
        reader->fail("the weights " + asset->id + " are for the variant " + asset->variant);
    } else if (asset->evaluation_only && request["accept_evaluation_only"] == false) {
        reader->fail("the weights " + asset->id +
                         " are for development and testing only and must not be shipped; set "
                         "accept_evaluation_only to use them",
                     "evaluation_only");
    }
}

// 要自己申请的权重：服务不能替用户下载，导入前要用户同意许可证。同意了的记在任务里。
void checkGatedWeights(Json* fetch, Reader* reader) {
    if (!reader->status().ok()) return;
    const WeightAsset& asset = *findWeightAsset((*fetch)["weights"].get<std::string>());
    if (asset.license_url.empty()) return;
    const bool accepted = reader->flag("accept_license");
    if (!fetch->contains("upload")) {
        reader->fail(
            "request the weights " + asset.id + " at " + asset.page + " and import the file",
            "gated");
    } else if (!accepted) {
        reader->fail("accept the license of " + asset.id + " first: " + asset.license_url,
                     "license_not_accepted");
    }
    (*fetch)["accept_license"] = accepted;
}

bool isNumbers(const Json& value, std::size_t count) {
    return value.is_array() && value.size() == count &&
           std::all_of(value.begin(), value.end(), [](const Json& v) { return v.is_number(); });
}

// [左, 上, 宽, 高]，不能是空的。
bool isBox(const Json& value) {
    return isNumbers(value, 4) && value[2].get<double>() > 0 && value[3].get<double>() > 0;
}

// 一组框或点；没写时是空的。
Json parseList(const Json& body, const char* name, bool (*is_valid)(const Json&),
               std::size_t max_count, Reader* reader) {
    if (!reader->has(name)) return Json::array();
    const Json& list = body[name];
    if (!list.is_array() || list.size() > max_count ||
        !std::all_of(list.begin(), list.end(), is_valid)) {
        reader->fail(std::string(name) + " is not valid");
        return Json::array();
    }
    return list;
}

bool isPoint(const Json& value) { return isNumbers(value, 3) && (value[2] == 0 || value[2] == 1); }

void parseSegment(const Json& body, Json* out, Reader* reader) {
    const Json points = parseList(body, "points", isPoint, kMaxPoints, reader);
    const Json box = reader->has("box") ? body["box"] : Json();
    if (!box.is_null() && !isBox(box)) reader->fail("box is not valid");
    const bool wanted =
        std::any_of(points.begin(), points.end(), [](const Json& point) { return point[2] == 1; });
    if (!wanted && box.is_null()) reader->fail("give a point on the object or a box around it");
    (*out)["points"] = points;
    (*out)["box"] = box;
}

// 不写时是 0.5。
Json parseThreshold(const Json& body, Reader* reader) {
    const Json threshold = reader->has("threshold") ? body["threshold"] : Json(0.5);
    if (!threshold.is_number() || !(threshold.get<double>() >= 0) ||
        !(threshold.get<double>() <= 1)) {
        reader->fail("threshold must be a number from 0 to 1");
    }
    return threshold;
}

void parseFind(const Json& body, Json* out, Reader* reader) {
    const Json boxes = parseList(body, "boxes", isBox, kMaxExamples, reader);
    const Json exclude = parseList(body, "exclude", isBox, kMaxExamples, reader);
    if (boxes.size() + exclude.size() > kMaxExamples) {
        reader->fail("boxes and exclude hold at most " + std::to_string(kMaxExamples) + " boxes");
    }
    const std::string text = reader->text("text", false);
    if (boxes.empty() && text.empty()) reader->fail("give boxes or text");
    (*out)["boxes"] = boxes;
    (*out)["exclude"] = exclude;
    (*out)["text"] = text.empty() ? Json() : Json(text);
    (*out)["threshold"] = parseThreshold(body, reader);
}

// 一个类别叫什么：模型只懂英文，别的字当成打错了。
bool isPrompt(const Json& value) {
    if (!value.is_object() || !value.contains("class_id") || !value.contains("text") ||
        !value["class_id"].is_number_integer() || !value["text"].is_string()) {
        return false;
    }
    const std::string text = value["text"].get<std::string>();
    return text.size() <= kMaxPromptChars && text.find_first_not_of(' ') != std::string::npos &&
           std::all_of(text.begin(), text.end(), [](char c) { return c >= ' ' && c <= '~'; });
}

Json parsePrelabel(const Json& body, Reader* reader) {
    Json out;
    out["dataset"] = reader->text("dataset", true);
    out["prompts"] = Json::array();
    for (const Json& prompt : parseList(body, "prompts", isPrompt, kMaxPrompts, reader)) {
        out["prompts"].push_back({{"class_id", prompt["class_id"]}, {"text", prompt["text"]}});
    }
    if (out["prompts"].empty()) reader->fail("give an English phrase for at least one class");
    out["threshold"] = parseThreshold(body, reader);
    return out;
}

}  // namespace

Status parseJobRequest(const Json& body, Json* out, std::string* reason) {
    reason->clear();
    if (!body.is_object()) {
        return Status(StatusCode::kInvalidArgument, "the request body must be a JSON object");
    }
    Reader reader(body, reason);
    const std::string kind =
        reader.choice("kind", {"check_dataset", "fetch_weights", "convert", "train", "prelabel"});
    Json fields;
    if (kind == "check_dataset") {
        fields["dataset"] = reader.text("dataset", true);
    } else if (kind == "fetch_weights") {
        fields["weights"] = reader.text("weights", true);
        if (reader.has("upload")) fields["upload"] = reader.text("upload", true);
        fields["accept_evaluation_only"] = reader.flag("accept_evaluation_only");
        checkWeights(fields, "", &reader);
        checkGatedWeights(&fields, &reader);
    } else if (kind == "convert") {
        fields = parseConvert(&reader);
        checkWeights(fields, "convert", &reader);
    } else if (kind == "prelabel") {
        fields = parsePrelabel(body, &reader);
    } else if (kind == "train") {
        fields = parseTrain(body, &reader);
        if (reader.status().ok() && fields.contains("init") && fields["init"].contains("weights")) {
            const WeightAsset* asset =
                findWeightAsset(fields["init"]["weights"].get<std::string>());
            const std::string variant = fields["variant"].get<std::string>();
            const bool variant_ok =
                asset != nullptr &&
                (isDFineVariant(variant) ? asset->variant == variant : asset->variant.empty());
            if (asset == nullptr || asset->use != "init" ||
                !contains(asset->tasks, fields["task"].get<std::string>()) || !variant_ok) {
                reader.fail("these weights cannot be used to start this training");
            }
        }
    }
    if (!reader.status().ok()) return reader.status();
    *out = Json::object();
    (*out)["kind"] = kind;
    for (const auto& item : fields.items()) (*out)[item.key()] = item.value();
    return Status::Ok();
}

Status parseSetupRequest(const Json& body, const std::string& default_dir, Json* out,
                         std::string* reason) {
    reason->clear();
    if (!body.is_object()) {
        return Status(StatusCode::kInvalidArgument, "the request body must be a JSON object");
    }
    Reader reader(body, reason);
    for (const auto& item : body.items()) {
        if (!contains({"check_only", "dir", "source", "proxy"}, item.key())) {
            reader.fail(item.key() + " is not supported here");
        }
    }
    Json fields;
    fields["check_only"] = reader.flag("check_only");
    const std::string dir = reader.text("dir", false);
    if (!dir.empty() && !std::filesystem::u8path(dir).is_absolute()) {
        reader.fail("dir must be an absolute path", "bad_dir");
    }
    fields["dir"] = dir.empty() ? default_dir : displayPath(dir);
    fields["source"] =
        reader.has("source") ? reader.choice("source", {"official", "china"}) : "official";
    const std::string proxy = reader.text("proxy", false);
    fields["proxy"] = proxy.empty() ? Json() : Json(proxy);
    std::string host;
    std::uint16_t port = 0;
    if (!proxy.empty() && !parseProxy(proxy, &host, &port)) {
        reader.fail("proxy must be http://<host>:<port> without a user name");
    }
    if (reader.status().ok()) *out = std::move(fields);
    return reader.status();
}

Status parseAssistantRequest(const std::string& method, const Json& body, Json* out) {
    if (!body.is_object()) {
        return Status(StatusCode::kInvalidArgument, "the request body must be a JSON object");
    }
    std::string reason;  // 这里的错误都没有 reason
    Reader reader(body, &reason);
    Json fields = {{"method", method}};
    fields["dataset"] = reader.text("dataset", true);
    fields["image"] = reader.text("image", true);
    fields["region"] = reader.has("region") ? body["region"] : Json();
    if (!fields["region"].is_null() && !isBox(fields["region"])) {
        reader.fail("region is not valid");
    }
    if (method == "segment") parseSegment(body, &fields, &reader);
    if (method == "find") parseFind(body, &fields, &reader);
    if (reader.status().ok()) *out = std::move(fields);
    return reader.status();
}

}  // namespace station
}  // namespace oi
