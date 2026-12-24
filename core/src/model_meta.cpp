// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 读取 model.json（oi/model_meta.h）。检查规则与 python/oi_tools/model_meta.py 的
// ModelMeta.validate 相同。
#include "oi/model_meta.h"

#include <cmath>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <set>
#include <string>
#include <vector>

#include "json.h"

namespace oi {
namespace {

const std::set<std::string> kTasks = {"detect",   "segment",     "anomaly",
                                      "classify", "text_detect", "text_recognize"};
const std::set<std::string> kColors = {"rgb", "bgr", "gray"};
const std::set<std::string> kKeys = {"name",           "task",           "architecture",
                                     "license",        "source",         "input_width",
                                     "input_height",   "input_channels", "color",
                                     "resize",         "mean",           "std",
                                     "classes",        "max_detections", "onnx_opset",
                                     "schema_version", "evaluation_only"};
// 输入尺寸和数量类字段的上限，防止写错的大数造成后续分配失败。
constexpr std::int64_t kMaxInputSize = 16384;
constexpr std::int64_t kMaxCount = 1000000;

Status invalid(const json::Value& at, const std::string& message) {
    return {StatusCode::kInvalidArgument, at.position() + ": " + message};
}

Status invalid(const std::string& message) { return {StatusCode::kInvalidArgument, message}; }

Status readString(const json::Value& root, const char* key, bool required, std::string* out) {
    const json::Value* v = root.find(key);
    if (v == nullptr) {
        return required ? invalid(root, "model.json needs \"" + std::string(key) + "\"")
                        : Status::Ok();
    }
    if (!v->isString()) return invalid(*v, "\"" + std::string(key) + "\" must be a string");
    *out = v->asString();
    return Status::Ok();
}

Status readInt(const json::Value& root, const char* key, bool required, std::int64_t lo,
               std::int64_t hi, int* out) {
    const json::Value* v = root.find(key);
    if (v == nullptr) {
        return required ? invalid(root, "model.json needs \"" + std::string(key) + "\"")
                        : Status::Ok();
    }
    if (!v->isInt() || v->asInt() < lo || v->asInt() > hi) {
        return invalid(*v, "\"" + std::string(key) + "\" must be an integer in [" +
                               std::to_string(lo) + ", " + std::to_string(hi) + "]");
    }
    *out = static_cast<int>(v->asInt());
    return Status::Ok();
}

Status readBool(const json::Value& root, const char* key, bool* out) {
    const json::Value* v = root.find(key);
    if (v == nullptr) return Status::Ok();
    if (!v->isBool()) return invalid(*v, "\"" + std::string(key) + "\" must be true or false");
    *out = v->asBool();
    return Status::Ok();
}

Status readNumbers(const json::Value& root, const char* key, std::vector<double>* out) {
    const json::Value* v = root.find(key);
    if (v == nullptr) return Status::Ok();
    if (!v->isArray()) return invalid(*v, "\"" + std::string(key) + "\" must be an array");
    std::vector<double> values;
    for (const auto& item : v->asArray()) {
        if (!item.isNumber() || !std::isfinite(item.asDouble())) {
            return invalid(item, "\"" + std::string(key) + "\" must hold finite numbers");
        }
        values.push_back(item.asDouble());
    }
    *out = std::move(values);
    return Status::Ok();
}

Status readStrings(const json::Value& root, const char* key, std::vector<std::string>* out) {
    const json::Value* v = root.find(key);
    if (v == nullptr) return Status::Ok();
    if (!v->isArray()) return invalid(*v, "\"" + std::string(key) + "\" must be an array");
    std::vector<std::string> values;
    for (const auto& item : v->asArray()) {
        if (!item.isString()) {
            return invalid(item, "\"" + std::string(key) + "\" must hold strings");
        }
        values.push_back(item.asString());
    }
    *out = std::move(values);
    return Status::Ok();
}

// 每种任务只有一种缩放方式。
std::string resizeOf(const std::string& task) {
    if (task == "text_detect") return "keep_ratio";
    if (task == "text_recognize") return "fit_height";
    return "stretch";
}

// 内容检查，与 Python 的 ModelMeta.validate 一一对应。
Status validate(const ModelMeta& m) {
    if (m.schema_version != kModelMetaSchemaVersion) {
        return invalid("unsupported schema_version " + std::to_string(m.schema_version) +
                       " (expected " + std::to_string(kModelMetaSchemaVersion) + ")");
    }
    if (kTasks.count(m.task) == 0) {
        return invalid(
            "task must be one of detect, segment, anomaly, classify, text_detect, text_recognize; "
            "got \"" +
            m.task + "\"");
    }
    if (m.name.empty()) return invalid("name must not be empty");
    if (m.architecture.empty()) return invalid("architecture must not be empty");
    if (m.license.empty()) return invalid("license is required");
    if (kColors.count(m.color) == 0) {
        return invalid("color must be one of rgb, bgr, gray; got \"" + m.color + "\"");
    }
    const int expected_channels = m.color == "gray" ? 1 : 3;
    if (m.input_channels != expected_channels) {
        return invalid("color \"" + m.color +
                       "\" needs input_channels = " + std::to_string(expected_channels) + ", got " +
                       std::to_string(m.input_channels));
    }
    if (m.resize != resizeOf(m.task)) {
        return invalid("task \"" + m.task + "\" needs resize \"" + resizeOf(m.task) + "\"; got \"" +
                       m.resize + "\"");
    }
    if (m.mean.size() != static_cast<std::size_t>(m.input_channels) ||
        m.stddev.size() != static_cast<std::size_t>(m.input_channels)) {
        return invalid("mean/std length must equal input_channels");
    }
    for (double s : m.stddev) {
        if (!(s > 0.0)) return invalid("std values must be positive");
    }
    const int min_opset = m.task == "text_detect" || m.task == "text_recognize" ? 11 : 17;
    if (m.onnx_opset < min_opset) {
        return invalid("ONNX opset must be >= " + std::to_string(min_opset));
    }
    if (m.task != "anomaly") {
        bool any_class = false;
        for (const auto& c : m.classes) any_class = any_class || !c.empty();
        if (!any_class) {
            return invalid("task \"" + m.task + "\" needs at least one non-empty class name");
        }
    }
    if (m.task == "text_recognize" && !m.classes.front().empty()) {
        return invalid("the first class of task \"text_recognize\" must be empty (the CTC blank)");
    }
    return Status::Ok();
}

Status parseRoot(const json::Value& root, ModelMeta* out) {
    if (!root.isObject()) return invalid(root, "model.json must be a JSON object");
    for (const auto& member : root.asObject()) {
        if (kKeys.count(member.first) == 0) {
            return invalid(member.second, "unknown key \"" + member.first + "\" in model.json");
        }
    }

    // 先看格式版本：版本不对时其它字段的含义可能不同，不再往下读。
    ModelMeta m;
    Status st = readInt(root, "schema_version", true, 1, 1000000, &m.schema_version);
    if (!st.ok()) return st;
    if (m.schema_version != kModelMetaSchemaVersion) {
        return invalid(*root.find("schema_version"),
                       "unsupported schema_version " + std::to_string(m.schema_version) +
                           " (expected " + std::to_string(kModelMetaSchemaVersion) + ")");
    }

    st = readString(root, "name", true, &m.name);
    if (st.ok()) st = readString(root, "task", true, &m.task);
    if (st.ok()) st = readString(root, "architecture", true, &m.architecture);
    if (st.ok()) st = readString(root, "license", true, &m.license);
    if (st.ok()) st = readString(root, "source", false, &m.source);
    if (st.ok()) st = readInt(root, "input_width", true, 1, kMaxInputSize, &m.input_width);
    if (st.ok()) st = readInt(root, "input_height", true, 1, kMaxInputSize, &m.input_height);
    if (st.ok()) st = readInt(root, "input_channels", false, 1, 4, &m.input_channels);
    if (st.ok()) st = readString(root, "color", false, &m.color);
    if (st.ok()) st = readString(root, "resize", false, &m.resize);
    if (st.ok()) st = readNumbers(root, "mean", &m.mean);
    if (st.ok()) st = readNumbers(root, "std", &m.stddev);
    if (st.ok()) st = readStrings(root, "classes", &m.classes);
    if (st.ok()) st = readInt(root, "max_detections", false, 0, kMaxCount, &m.max_detections);
    if (st.ok()) st = readInt(root, "onnx_opset", false, 1, kMaxCount, &m.onnx_opset);
    if (st.ok()) st = readBool(root, "evaluation_only", &m.evaluation_only);
    if (!st.ok()) return st;

    st = validate(m);
    if (!st.ok()) return st;
    *out = std::move(m);
    return Status::Ok();
}

}  // namespace

Status parseModelMeta(const std::string& json_text, ModelMeta* out) {
    if (out == nullptr) return invalid("parseModelMeta: out is null");
    try {
        json::Value root;
        Status st = json::parse(json_text, &root);
        if (!st.ok()) return st;
        return parseRoot(root, out);
    } catch (const std::exception& e) {
        return {StatusCode::kInternal, std::string("failed to parse model.json: ") + e.what()};
    }
}

Status loadModelMetaFile(const std::string& utf8_path, ModelMeta* out) {
    if (out == nullptr) return invalid("loadModelMetaFile: out is null");
    try {
        std::ifstream file(std::filesystem::u8path(utf8_path), std::ios::binary);
        if (!file) return {StatusCode::kNotFound, "cannot open model.json " + utf8_path};
        const std::string text((std::istreambuf_iterator<char>(file)),
                               std::istreambuf_iterator<char>());
        Status st = parseModelMeta(text, out);
        if (!st.ok()) return {st.code(), utf8_path + ": " + st.message()};
        return Status::Ok();
    } catch (const std::exception& e) {
        return {StatusCode::kInternal, utf8_path + ": " + e.what()};
    }
}

}  // namespace oi
