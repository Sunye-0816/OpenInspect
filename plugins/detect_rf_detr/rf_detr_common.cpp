// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// RF-DETR 检测与分割算子的插件内部共用实现。
#include "rf_detr_common.h"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <utility>
#include <variant>

#include "oi/license_policy.h"
#include "oi/select_backend.h"

namespace fs = std::filesystem;

namespace oi_rf_detr {
namespace {

inline float stableSigmoid(float x) {
    if (x >= 0.0f) {
        const float z = std::exp(-x);
        return 1.0f / (1.0f + z);
    }
    const float z = std::exp(x);
    return z / (1.0f + z);
}

std::string joinOutputNames(const std::vector<oi::TensorDesc>& outputs) {
    std::string names;
    for (std::size_t i = 0; i < outputs.size(); ++i) {
        if (i > 0) names += (i + 1 == outputs.size() ? " and " : ", ");
        names += "'" + outputs[i].name + "'";
    }
    return names;
}

}  // namespace

oi::ParamDef makeAdvancedParam(oi::ParamDef def) {
    def.advanced = true;
    return def;
}

oi::ParamDef makeNeedsStopParam(oi::ParamDef def) {
    def.needs_stop = true;
    return def;
}

std::vector<oi::ParamDef> commonParams() {
    // 和 oi/inference.h 里 ModelSpec::precision 的取值一致。
    const std::vector<oi::ParamChoice> precision_choices = {
        {"fp32", "fp32（32 位浮点）"}, {"fp16", "fp16（16 位浮点）"}, {"int8", "int8（8 位整数）"}};
    // 第六项起是界面用的中文名、单位等，见 oi/operator.h 的 ParamDef。
    return {
        makeNeedsStopParam({"model_path",
                            "Path to model.onnx (model.json is loaded from the same directory; "
                            "relative paths are resolved against the flow file)",
                            std::string(), 0, 0, "模型文件"}),
        makeNeedsStopParam(makeAdvancedParam(
            {"backend", "Inference backend name passed to Registry::createBackend",
             std::string("auto"), 0, 0, "推理后端"})),
        makeNeedsStopParam(makeAdvancedParam(
            {"device",
             "Target device passed verbatim to ModelSpec::device (e.g. \"auto\", \"cpu\", "
             "\"gpu\", \"gpu:0\")",
             std::string("auto"), 0, 0, "设备"})),
        makeNeedsStopParam(makeAdvancedParam(
            {"precision",
             "Inference precision passed verbatim to ModelSpec::precision; backends reject values "
             "they do not support",
             std::string("fp32"), 0, 0, "精度", "", precision_choices})),
        {"score_threshold", "Keep detections with sigmoid score strictly greater than this", 0.5,
         0.0, 1.0, "最低置信度"},
        makeAdvancedParam(
            {"max_detections",
             "Top-K query/class pairs selected before thresholding (0 uses model.json value)",
             std::int64_t{0}, 0.0, static_cast<double>(kMaxDetectionsCap), "最多个数"}),
    };
}

std::string formatShape(const std::vector<std::int64_t>& shape) {
    std::string s = "[";
    for (std::size_t i = 0; i < shape.size(); ++i) {
        if (i > 0) s += ", ";
        s += std::to_string(shape[i]);
    }
    s += "]";
    return s;
}

oi::Status readStringParam(const oi::Params& params, const std::string& name, bool required,
                           const std::string& default_val, std::string* out) {
    const auto it = params.find(name);
    if (it == params.end()) {
        if (required) {
            return {oi::StatusCode::kInvalidArgument, "parameter '" + name + "' is required"};
        }
        *out = default_val;
        return oi::Status::Ok();
    }
    const auto* val = std::get_if<std::string>(&it->second);
    if (val == nullptr) {
        return {oi::StatusCode::kInvalidArgument, "parameter '" + name + "' must be a string"};
    }
    if (required && val->empty()) {
        return {oi::StatusCode::kInvalidArgument, "parameter '" + name + "' must not be empty"};
    }
    *out = *val;
    return oi::Status::Ok();
}

oi::Status readDoubleParam(const oi::Params& params, const std::string& name, double default_val,
                           double lo, double hi, double* out) {
    const auto it = params.find(name);
    if (it == params.end()) {
        *out = default_val;
        return oi::Status::Ok();
    }
    double val = 0.0;
    if (const auto* d = std::get_if<double>(&it->second)) {
        val = *d;
    } else if (const auto* n = std::get_if<std::int64_t>(&it->second)) {
        val = static_cast<double>(*n);
    } else {
        return {oi::StatusCode::kInvalidArgument, "parameter '" + name + "' must be a number"};
    }
    if (!std::isfinite(val) || val < lo || val > hi) {
        return {oi::StatusCode::kInvalidArgument, "parameter '" + name + "' must be in [" +
                                                      std::to_string(lo) + ", " +
                                                      std::to_string(hi) + "]"};
    }
    *out = val;
    return oi::Status::Ok();
}

oi::Status readIntParam(const oi::Params& params, const std::string& name, std::int64_t default_val,
                        std::int64_t lo, std::int64_t hi, std::int64_t* out) {
    const auto it = params.find(name);
    if (it == params.end()) {
        *out = default_val;
        return oi::Status::Ok();
    }
    const auto* val = std::get_if<std::int64_t>(&it->second);
    if (val == nullptr) {
        return {oi::StatusCode::kInvalidArgument, "parameter '" + name + "' must be an integer"};
    }
    if (*val < lo || *val > hi) {
        return {oi::StatusCode::kInvalidArgument, "parameter '" + name + "' must be in [" +
                                                      std::to_string(lo) + ", " +
                                                      std::to_string(hi) + "]"};
    }
    *out = *val;
    return oi::Status::Ok();
}

oi::Status parseCommonParams(const oi::Params& params, CommonParams* out) {
    CommonParams parsed;
    oi::Status st = readStringParam(params, "model_path", true, "", &parsed.model_path);
    if (!st.ok()) return st;
    st = readStringParam(params, "backend", false, "auto", &parsed.backend_name);
    if (!st.ok()) return st;
    if (parsed.backend_name.empty()) {
        return {oi::StatusCode::kInvalidArgument, "parameter 'backend' must not be empty"};
    }
    st = readStringParam(params, "device", false, "auto", &parsed.device);
    if (!st.ok()) return st;
    st = readStringParam(params, "precision", false, "fp32", &parsed.precision);
    if (!st.ok()) return st;
    st = readDoubleParam(params, "score_threshold", 0.5, 0.0, 1.0, &parsed.score_threshold);
    if (!st.ok()) return st;
    st = readIntParam(params, "max_detections", 0, 0, kMaxDetectionsCap, &parsed.max_detections);
    if (!st.ok()) return st;
    *out = std::move(parsed);
    return oi::Status::Ok();
}

oi::Status loadAndCheckModelMeta(const std::string& model_path, const std::string& expected_task,
                                 const std::vector<std::string>& allowed_arch_prefixes,
                                 oi::ModelMeta* out_meta, std::string* out_meta_path) {
    const fs::path onnx_path = fs::u8path(model_path);
    const fs::path meta_path = onnx_path.parent_path() / "model.json";
    const std::string meta_path_u8 = meta_path.u8string();

    oi::ModelMeta meta;
    oi::Status st = oi::loadModelMetaFile(meta_path_u8, &meta);
    if (!st.ok()) return st;

    if (meta.task != expected_task) {
        std::string hint;
        if (expected_task == "detect" && meta.task == "segment") {
            hint = " (use segment.rf_detr for segmentation models)";
        } else if (expected_task == "segment" && meta.task == "detect") {
            hint = " (use detect.rf_detr for detection models)";
        }
        return {oi::StatusCode::kInvalidArgument, "model.json task must be \"" + expected_task +
                                                      "\", got \"" + meta.task + "\"" + hint};
    }
    if (expected_task == "detect" && meta.architecture.rfind("rf-detr-seg-", 0) == 0) {
        return {oi::StatusCode::kInvalidArgument,
                "model.json architecture \"" + meta.architecture +
                    "\" is a segmentation model (use segment.rf_detr)"};
    }
    const bool arch_ok = std::any_of(allowed_arch_prefixes.begin(), allowed_arch_prefixes.end(),
                                     [&](const std::string& prefix) {
                                         return meta.architecture.size() > prefix.size() &&
                                                meta.architecture.rfind(prefix, 0) == 0;
                                     });
    if (!arch_ok) {
        std::string expected_prefixes;
        for (std::size_t i = 0; i < allowed_arch_prefixes.size(); ++i) {
            if (i > 0) expected_prefixes += (i + 1 == allowed_arch_prefixes.size() ? " or " : ", ");
            expected_prefixes += "\"" + allowed_arch_prefixes[i] + "\"";
        }
        std::string hint;
        if (expected_task == "segment" && meta.architecture.size() > 8 &&
            (meta.architecture.rfind("rf-detr-", 0) == 0 ||
             meta.architecture.rfind("d-fine-", 0) == 0)) {
            hint = " (use detect.rf_detr for detection models)";
        }
        return {oi::StatusCode::kInvalidArgument,
                "model.json architecture must start with " + expected_prefixes +
                    " (with non-empty suffix), got \"" + meta.architecture + "\"" + hint};
    }
    if (meta.resize != "stretch") {
        return {oi::StatusCode::kInvalidArgument,
                "model.json resize must be \"stretch\", got \"" + meta.resize + "\""};
    }

    // 按 AGENTS.md 第 1 节第 7 条，运行时加载的模型同样经过许可证闸门检查。
    if (oi::evaluateLicense(meta.license) == oi::LicenseDecision::kDenied) {
        return {oi::StatusCode::kPermissionDenied,
                "model '" + meta.name + "' declares license '" + meta.license +
                    "', which does not allow closed-source commercial use"};
    }

    *out_meta = std::move(meta);
    if (out_meta_path != nullptr) *out_meta_path = meta_path_u8;
    return oi::Status::Ok();
}

oi::Status createAndLoadBackend(const oi::Registry* registry, const char* op_name,
                                const CommonParams& params, const std::string& meta_path,
                                std::unique_ptr<oi::IInferenceBackend>* out_backend) {
    if (registry == nullptr) {
        return {
            oi::StatusCode::kFailedPrecondition,
            std::string(op_name) + " needs a host registry (call setHost or run inside oi::Flow)"};
    }

    std::unique_ptr<oi::IInferenceBackend> backend;
    oi::Status st = oi::selectBackend(*registry, params.backend_name, params.device, &backend);
    if (!st.ok()) return st;

    oi::ModelSpec spec;
    spec.onnx_path = params.model_path;
    spec.meta_path = meta_path;
    spec.device = params.device;
    spec.precision = params.precision;
    st = backend->load(spec);
    if (!st.ok()) return st;

    *out_backend = std::move(backend);
    return oi::Status::Ok();
}

oi::Status validateInputTensor(const std::vector<oi::TensorDesc>& inputs, const oi::ModelMeta& meta,
                               std::string* out_input_name) {
    if (inputs.size() != 1) {
        return {oi::StatusCode::kInvalidArgument,
                "expected 1 model input, backend reported " + std::to_string(inputs.size())};
    }
    const auto& in_desc = inputs[0];
    const std::vector<std::int64_t> expected_in = {1, meta.input_channels, meta.input_height,
                                                   meta.input_width};
    const bool in_shape_ok =
        in_desc.shape.size() == 4 && (in_desc.shape[0] == 1 || in_desc.shape[0] == -1) &&
        in_desc.shape[1] == meta.input_channels && in_desc.shape[2] == meta.input_height &&
        in_desc.shape[3] == meta.input_width;
    if (!in_shape_ok) {
        return {oi::StatusCode::kInvalidArgument,
                "model input '" + in_desc.name + "' shape mismatch: expected " +
                    formatShape(expected_in) + " (or batch -1), got " + formatShape(in_desc.shape)};
    }
    if (out_input_name != nullptr) *out_input_name = in_desc.name;
    return oi::Status::Ok();
}

oi::Status validateDetsLabelsOutputs(const std::vector<oi::TensorDesc>& outputs,
                                     std::size_t expected_classes,
                                     std::size_t expected_output_count, DetsLabelsBinding* out) {
    if (outputs.size() != expected_output_count) {
        const std::string expected_names =
            expected_output_count == 2 ? "('dets' and 'labels')" : "('dets', 'labels' and 'masks')";
        return {oi::StatusCode::kInvalidArgument,
                "expected " + std::to_string(expected_output_count) + " model outputs " +
                    expected_names + ", backend reported " + std::to_string(outputs.size())};
    }

    int dets_idx = -1;
    int labels_idx = -1;
    for (std::size_t idx = 0; idx < outputs.size(); ++idx) {
        if (outputs[idx].name == "dets") {
            if (dets_idx >= 0) {
                return {oi::StatusCode::kInvalidArgument, "duplicate model output 'dets'"};
            }
            dets_idx = static_cast<int>(idx);
        } else if (outputs[idx].name == "labels") {
            if (labels_idx >= 0) {
                return {oi::StatusCode::kInvalidArgument, "duplicate model output 'labels'"};
            }
            labels_idx = static_cast<int>(idx);
        }
    }
    if (dets_idx < 0 || labels_idx < 0) {
        return {
            oi::StatusCode::kInvalidArgument,
            "expected model outputs named 'dets' and 'labels', got " + joinOutputNames(outputs)};
    }

    const auto& dets_desc = outputs[static_cast<std::size_t>(dets_idx)];
    const auto& labels_desc = outputs[static_cast<std::size_t>(labels_idx)];
    if (dets_desc.shape.size() != 3 || dets_desc.shape[0] != 1 || dets_desc.shape[1] <= 0 ||
        dets_desc.shape[2] != 4) {
        return {oi::StatusCode::kInvalidArgument,
                "output 'dets' shape mismatch: expected [1, Q, 4], got " +
                    formatShape(dets_desc.shape)};
    }
    const std::int64_t expected_c = static_cast<std::int64_t>(expected_classes);
    if (labels_desc.shape.size() != 3 || labels_desc.shape[0] != 1 ||
        labels_desc.shape[1] != dets_desc.shape[1] || labels_desc.shape[2] != expected_c) {
        return {oi::StatusCode::kInvalidArgument, "output 'labels' shape mismatch: expected [1, " +
                                                      std::to_string(dets_desc.shape[1]) + ", " +
                                                      std::to_string(expected_c) + "], got " +
                                                      formatShape(labels_desc.shape)};
    }

    out->dets_index = static_cast<std::size_t>(dets_idx);
    out->labels_index = static_cast<std::size_t>(labels_idx);
    out->num_queries = static_cast<std::size_t>(dets_desc.shape[1]);
    out->num_classes = static_cast<std::size_t>(labels_desc.shape[2]);
    return oi::Status::Ok();
}

void selectQueries(const std::vector<float>& labels_data, std::size_t num_queries,
                   std::size_t num_classes, const std::vector<std::string>& classes,
                   double score_threshold, std::size_t max_detections,
                   std::vector<Candidate>* scratch_candidates, std::vector<SelectedQuery>* out) {
    scratch_candidates->clear();
    const std::size_t total_pairs = num_queries * num_classes;
    for (std::size_t idx = 0; idx < total_pairs; ++idx) {
        const float score = stableSigmoid(labels_data[idx]);
        if (static_cast<double>(score) > score_threshold) {
            scratch_candidates->push_back({score, idx});
        }
    }

    const auto cmp = [](const Candidate& a, const Candidate& b) {
        if (a.score != b.score) return a.score > b.score;
        return a.flat_idx < b.flat_idx;
    };
    const std::size_t keep = (max_detections > 0 && max_detections < scratch_candidates->size())
                                 ? max_detections
                                 : scratch_candidates->size();
    if (keep < scratch_candidates->size()) {
        std::partial_sort(scratch_candidates->begin(),
                          scratch_candidates->begin() + static_cast<std::ptrdiff_t>(keep),
                          scratch_candidates->end(), cmp);
        scratch_candidates->resize(keep);
    } else {
        std::sort(scratch_candidates->begin(), scratch_candidates->end(), cmp);
    }

    out->clear();
    out->reserve(scratch_candidates->size());
    for (const Candidate& cand : *scratch_candidates) {
        const std::size_t q = cand.flat_idx / num_classes;
        const std::size_t c = cand.flat_idx % num_classes;
        if (classes[c].empty()) continue;
        out->push_back({q, static_cast<int>(c), cand.score});
    }
}

oi::Region decodeBox(const float* dets_data, std::size_t query_index, int image_width,
                     int image_height) {
    const double img_w = static_cast<double>(image_width);
    const double img_h = static_cast<double>(image_height);
    const float* box = dets_data + query_index * 4;
    const double cx_n = static_cast<double>(box[0]);
    const double cy_n = static_cast<double>(box[1]);
    const double w_n = static_cast<double>(box[2]);
    const double h_n = static_cast<double>(box[3]);

    const double x1 = std::clamp((cx_n - w_n * 0.5) * img_w, 0.0, img_w);
    const double y1 = std::clamp((cy_n - h_n * 0.5) * img_h, 0.0, img_h);
    const double x2 = std::clamp((cx_n + w_n * 0.5) * img_w, 0.0, img_w);
    const double y2 = std::clamp((cy_n + h_n * 0.5) * img_h, 0.0, img_h);

    oi::Region r;
    r.kind = oi::Region::Kind::kRect;
    r.cx = (x1 + x2) * 0.5 - 0.5;
    r.cy = (y1 + y2) * 0.5 - 0.5;
    r.width = x2 - x1;
    r.height = y2 - y1;
    r.angle_deg = 0.0;
    return r;
}

}  // namespace oi_rf_detr
