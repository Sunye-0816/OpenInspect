// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// Dinomaly 缺陷检测插件 anomaly.dinomaly：通过宿主注册表获取推理后端（编译时不依赖 ONNX
// Runtime）， 复用 oi::model_input 按 model.json 约定预处理图像，按输出名读取 pred_score 和
// anomaly_map， 输出 AnomalyResult、double 分数与进入总判定的 Measurement。
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <filesystem>
#include <limits>
#include <memory>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "oi/inference.h"
#include "oi/license_policy.h"
#include "oi/model_input.h"
#include "oi/model_meta.h"
#include "oi/plugin_api.h"
#include "oi/select_backend.h"

namespace fs = std::filesystem;

namespace {

constexpr char kOpName[] = "anomaly.dinomaly";
constexpr char kOpVersion[] = "0.2.0";
// OpenCV 在 macOS 和 Linux 上静态链接并携带 zlib，与 detect.rf_detr 保持一致。
constexpr char kOpLicense[] = "Apache-2.0 AND Zlib";
constexpr char kArchPrefix[] = "dinomaly-";
constexpr std::size_t kArchPrefixLen = sizeof(kArchPrefix) - 1;
constexpr std::int64_t kMaxHeatmapDim = 16384;

// 不常改的参数：界面的参数面板里默认收起。
oi::ParamDef advancedParam(oi::ParamDef def) {
    def.advanced = true;
    return def;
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

std::string formatOutputNames(const std::vector<oi::TensorDesc>& descs) {
    std::string s = "[";
    for (std::size_t i = 0; i < descs.size(); ++i) {
        if (i > 0) s += ", ";
        s += "'" + descs[i].name + "'";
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

// 读取 (lo, hi] 半开区间浮点参数（threshold 不允许 0：Measurement 约定上下限全 0 表示不判定）。
oi::Status readThresholdParam(const oi::Params& params, const std::string& name, double default_val,
                              double* out) {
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
    if (!std::isfinite(val) || !(val > 0.0) || val > 1.0) {
        return {oi::StatusCode::kInvalidArgument,
                "parameter '" + name + "' must be in (0, 1] (0 is not allowed)"};
    }
    *out = val;
    return oi::Status::Ok();
}

const oi::Tensor* findOutputTensor(const std::vector<oi::Tensor>& outputs, std::size_t hint_idx,
                                   const char* name) {
    if (hint_idx < outputs.size() &&
        (outputs[hint_idx].name == name || outputs[hint_idx].name.empty())) {
        return &outputs[hint_idx];
    }
    for (const auto& t : outputs) {
        if (t.name == name) return &t;
    }
    return nullptr;
}

class AnomalyDinomalyOp : public oi::IOperator {
public:
    oi::OperatorInfo info() const override {
        oi::OperatorInfo i;
        i.name = kOpName;
        i.label = "缺陷检测（Dinomaly）";
        i.version = kOpVersion;
        i.license = kOpLicense;
        i.summary =
            "Run an exported Dinomaly anomaly detection model via the host inference backend. "
            "Reads model.json next to model_path and preprocesses U8/U16/F32 images with "
            "oi::model_input. Outputs a normalized image-level anomaly score in [0, 1] (0.5 is "
            "the training threshold; score > threshold yields FAIL, score <= threshold yields "
            "PASS), a single-channel F32 heatmap of size h x w in [0, 1] (0.5 is the pixel-level "
            "threshold) stretched over the full input image where heatmap pixel (u, v) maps to "
            "input pixel ((u + 0.5) * W / w - 0.5, (v + 0.5) * H / h - 0.5), and a Measurement "
            "named 'anomaly_score' with bounds [0, threshold].";
        i.inputs = {{"image", "Image", "图像"}};
        i.outputs = {{"result", "AnomalyResult", "异常结果"},
                     {"score", "double", "异常分数"},
                     {"measurements", "std::vector<Measurement>", "测量值"}};
        // 和 oi/inference.h 里 ModelSpec::precision 的取值一致。
        const std::vector<oi::ParamChoice> precision_choices = {{"fp32", "fp32（32 位浮点）"},
                                                                {"fp16", "fp16（16 位浮点）"},
                                                                {"int8", "int8（8 位整数）"}};
        // 第六项起是界面用的中文名、单位等，见 oi/operator.h 的 ParamDef。
        i.params = {
            {"model_path",
             "Path to model.onnx (model.json is loaded from the same directory; relative paths "
             "are resolved against the flow file)",
             std::string(), 0, 0, "模型文件"},
            advancedParam({"backend", "Inference backend name passed to Registry::createBackend",
                           std::string("auto"), 0, 0, "推理后端"}),
            advancedParam({"device",
                           "Target device passed verbatim to ModelSpec::device (e.g. \"auto\", "
                           "\"cpu\", \"gpu\", \"gpu:0\")",
                           std::string("auto"), 0, 0, "设备"}),
            advancedParam({"precision",
                           "Inference precision passed verbatim to ModelSpec::precision; backends "
                           "reject values they do not support",
                           std::string("fp32"), 0, 0, "精度", "", precision_choices}),
            {"threshold",
             "Normalized anomaly score threshold in (0, 1]; scores strictly greater than "
             "threshold are FAIL (0 is disallowed)",
             0.5, 0.0, 1.0, "判定阈值"},
        };
        return i;
    }

    void setHost(const oi::HostServices& host) override { host_registry_ = host.registry; }

    oi::Status init(const oi::Params& params) override {
        try {
            // 注册表只保证在 init() 返回前有效，取出后立刻清空成员指针。
            const oi::Registry* registry = host_registry_;
            host_registry_ = nullptr;
            initialized_ = false;
            backend_.reset();

            std::string model_path;
            std::string backend_name;
            std::string device;
            std::string precision;
            double threshold = 0.5;

            oi::Status st = readStringParam(params, "model_path", true, "", &model_path);
            if (!st.ok()) return st;
            st = readStringParam(params, "backend", false, "auto", &backend_name);
            if (!st.ok()) return st;
            if (backend_name.empty()) {
                return {oi::StatusCode::kInvalidArgument, "parameter 'backend' must not be empty"};
            }
            st = readStringParam(params, "device", false, "auto", &device);
            if (!st.ok()) return st;
            st = readStringParam(params, "precision", false, "fp32", &precision);
            if (!st.ok()) return st;
            st = readThresholdParam(params, "threshold", 0.5, &threshold);
            if (!st.ok()) return st;

            const fs::path onnx_path = fs::u8path(model_path);
            const fs::path meta_path = onnx_path.parent_path() / "model.json";
            oi::ModelMeta meta;
            st = oi::loadModelMetaFile(meta_path.u8string(), &meta);
            if (!st.ok()) return st;

            if (meta.task != "anomaly") {
                return {oi::StatusCode::kInvalidArgument,
                        "model.json task must be \"anomaly\", got \"" + meta.task + "\""};
            }
            if (meta.architecture.size() <= kArchPrefixLen ||
                meta.architecture.rfind(kArchPrefix, 0) != 0) {
                return {oi::StatusCode::kInvalidArgument,
                        "model.json architecture must start with \"dinomaly-\", got \"" +
                            meta.architecture + "\""};
            }
            if (meta.resize != "stretch") {
                return {oi::StatusCode::kInvalidArgument,
                        "model.json resize must be \"stretch\", got \"" + meta.resize + "\""};
            }

            if (oi::evaluateLicense(meta.license) == oi::LicenseDecision::kDenied) {
                return {oi::StatusCode::kPermissionDenied,
                        "model '" + meta.name + "' declares license '" + meta.license +
                            "', which does not allow closed-source commercial use"};
            }

            if (registry == nullptr) {
                return {oi::StatusCode::kFailedPrecondition,
                        "anomaly.dinomaly needs a host registry (call setHost or run inside "
                        "oi::Flow)"};
            }

            std::unique_ptr<oi::IInferenceBackend> backend;
            st = oi::selectBackend(*registry, backend_name, device, &backend);
            if (!st.ok()) return st;

            oi::ModelSpec spec;
            spec.onnx_path = model_path;
            spec.meta_path = meta_path.u8string();
            spec.device = device;
            spec.precision = precision;
            st = backend->load(spec);
            if (!st.ok()) return st;

            // 核对后端报告的输入张量形状：[1 或 -1, input_channels, input_height, input_width]。
            const auto backend_inputs = backend->inputs();
            if (backend_inputs.size() != 1) {
                return {oi::StatusCode::kInvalidArgument,
                        "expected 1 model input, backend reported " +
                            std::to_string(backend_inputs.size())};
            }
            const auto& in_desc = backend_inputs[0];
            const std::vector<std::int64_t> expected_in = {1, meta.input_channels,
                                                           meta.input_height, meta.input_width};
            const bool in_shape_ok =
                in_desc.shape.size() == 4 && (in_desc.shape[0] == 1 || in_desc.shape[0] == -1) &&
                in_desc.shape[1] == meta.input_channels && in_desc.shape[2] == meta.input_height &&
                in_desc.shape[3] == meta.input_width;
            if (!in_shape_ok) {
                return {oi::StatusCode::kInvalidArgument,
                        "model input '" + in_desc.name + "' shape mismatch: expected " +
                            formatShape(expected_in) + " (or batch -1), got " +
                            formatShape(in_desc.shape)};
            }

            // 按名字查找 pred_score 与 anomaly_map，其它输出（pred_label、pred_mask 等）忽略。
            const auto backend_outputs = backend->outputs();
            int score_idx = -1;
            int map_idx = -1;
            for (std::size_t idx = 0; idx < backend_outputs.size(); ++idx) {
                if (backend_outputs[idx].name == "pred_score") {
                    if (score_idx >= 0) {
                        return {oi::StatusCode::kInvalidArgument,
                                "duplicate model output 'pred_score' in " +
                                    formatOutputNames(backend_outputs)};
                    }
                    score_idx = static_cast<int>(idx);
                } else if (backend_outputs[idx].name == "anomaly_map") {
                    if (map_idx >= 0) {
                        return {oi::StatusCode::kInvalidArgument,
                                "duplicate model output 'anomaly_map' in " +
                                    formatOutputNames(backend_outputs)};
                    }
                    map_idx = static_cast<int>(idx);
                }
            }
            if (score_idx < 0 || map_idx < 0) {
                return {oi::StatusCode::kInvalidArgument,
                        "model outputs must include 'pred_score' and 'anomaly_map', got " +
                            formatOutputNames(backend_outputs)};
            }

            const auto& score_desc = backend_outputs[static_cast<std::size_t>(score_idx)];
            if (score_desc.shape.size() != 1 ||
                (score_desc.shape[0] != 1 && score_desc.shape[0] != -1)) {
                return {oi::StatusCode::kInvalidArgument,
                        "output 'pred_score' shape mismatch: expected [1] or [-1], got " +
                            formatShape(score_desc.shape) +
                            " (outputs: " + formatOutputNames(backend_outputs) + ")"};
            }

            const auto& map_desc = backend_outputs[static_cast<std::size_t>(map_idx)];
            const bool map_shape_ok =
                map_desc.shape.size() == 4 && (map_desc.shape[0] == 1 || map_desc.shape[0] == -1) &&
                map_desc.shape[1] == 1 &&
                (map_desc.shape[2] == -1 ||
                 (map_desc.shape[2] > 0 && map_desc.shape[2] <= kMaxHeatmapDim)) &&
                (map_desc.shape[3] == -1 ||
                 (map_desc.shape[3] > 0 && map_desc.shape[3] <= kMaxHeatmapDim));
            if (!map_shape_ok) {
                return {oi::StatusCode::kInvalidArgument,
                        "output 'anomaly_map' shape mismatch: expected [1|-1, 1, h, w], got " +
                            formatShape(map_desc.shape) +
                            " (outputs: " + formatOutputNames(backend_outputs) + ")"};
            }

            // 预分配输入张量、预处理缓冲与输出张量，避免 run() 反复分配。
            input_tensors_.resize(1);
            st = preprocessor_.init(meta, in_desc.name, &input_tensors_[0]);
            if (!st.ok()) return st;

            output_tensors_.clear();
            output_tensors_.resize(backend_outputs.size());
            for (std::size_t idx = 0; idx < backend_outputs.size(); ++idx) {
                output_tensors_[idx].name = backend_outputs[idx].name;
                output_tensors_[idx].shape.reserve(backend_outputs[idx].shape.size());
            }
            output_tensors_[static_cast<std::size_t>(score_idx)].data.reserve(1);
            if (map_desc.shape[2] > 0 && map_desc.shape[3] > 0) {
                output_tensors_[static_cast<std::size_t>(map_idx)].data.reserve(
                    static_cast<std::size_t>(map_desc.shape[2]) *
                    static_cast<std::size_t>(map_desc.shape[3]));
            }

            score_index_ = static_cast<std::size_t>(score_idx);
            map_index_ = static_cast<std::size_t>(map_idx);
            expected_map_h_ = map_desc.shape[2];
            expected_map_w_ = map_desc.shape[3];
            threshold_ = threshold;
            backend_ = std::move(backend);
            initialized_ = true;
            return oi::Status::Ok();
        } catch (const std::exception& e) {
            return {oi::StatusCode::kInternal, e.what()};
        } catch (...) {
            return {oi::StatusCode::kInternal, "unknown exception in anomaly.dinomaly::init"};
        }
    }

    oi::Status run(oi::Context& ctx, const std::vector<std::string>& input_keys,
                   const std::vector<std::string>& output_keys) override {
        try {
            if (!initialized_ || !backend_) {
                return {oi::StatusCode::kFailedPrecondition, "anomaly.dinomaly is not initialized"};
            }
            if (input_keys.size() != 1 || output_keys.size() != 3) {
                return {oi::StatusCode::kInvalidArgument,
                        "anomaly.dinomaly expects 1 input key and 3 output keys"};
            }
            const oi::Image* image = ctx.get<oi::Image>(input_keys[0]);
            if (image == nullptr || image->empty()) {
                return {oi::StatusCode::kInvalidArgument, "input image is missing or empty"};
            }

            const oi::Status pre_st = preprocessor_.preprocess(*image, &input_tensors_[0]);
            if (!pre_st.ok()) return pre_st;

            const oi::Status infer_st = backend_->infer(input_tensors_, &output_tensors_);
            if (!infer_st.ok()) return infer_st;

            const oi::Tensor* score_tensor =
                findOutputTensor(output_tensors_, score_index_, "pred_score");
            const oi::Tensor* map_tensor =
                findOutputTensor(output_tensors_, map_index_, "anomaly_map");
            if (score_tensor == nullptr || map_tensor == nullptr) {
                return {oi::StatusCode::kInternal,
                        "inference backend did not return 'pred_score' and 'anomaly_map'"};
            }

            if (score_tensor->data.size() != 1) {
                return {oi::StatusCode::kInternal,
                        "output 'pred_score' element count mismatch: expected 1, got " +
                            std::to_string(score_tensor->data.size())};
            }
            if (!score_tensor->shape.empty() &&
                (score_tensor->shape.size() != 1 || score_tensor->shape[0] != 1)) {
                return {oi::StatusCode::kInternal,
                        "output 'pred_score' runtime shape mismatch: expected [1], got " +
                            formatShape(score_tensor->shape)};
            }

            std::int64_t map_h = expected_map_h_;
            std::int64_t map_w = expected_map_w_;
            if (!map_tensor->shape.empty()) {
                if (map_tensor->shape.size() != 4 || map_tensor->shape[0] != 1 ||
                    map_tensor->shape[1] != 1 || map_tensor->shape[2] <= 0 ||
                    map_tensor->shape[3] <= 0 || map_tensor->shape[2] > kMaxHeatmapDim ||
                    map_tensor->shape[3] > kMaxHeatmapDim) {
                    return {oi::StatusCode::kInternal,
                            "output 'anomaly_map' runtime shape mismatch: got " +
                                formatShape(map_tensor->shape)};
                }
                if ((expected_map_h_ > 0 && map_tensor->shape[2] != expected_map_h_) ||
                    (expected_map_w_ > 0 && map_tensor->shape[3] != expected_map_w_)) {
                    return {oi::StatusCode::kInternal,
                            "output 'anomaly_map' runtime size changed unexpectedly: got " +
                                formatShape(map_tensor->shape)};
                }
                map_h = map_tensor->shape[2];
                map_w = map_tensor->shape[3];
            }
            if (map_h <= 0 || map_w <= 0) {
                return {oi::StatusCode::kInternal,
                        "output 'anomaly_map' has unresolved dynamic dimensions"};
            }

            const std::size_t expected_pixels =
                static_cast<std::size_t>(map_h) * static_cast<std::size_t>(map_w);
            if (map_tensor->data.size() != expected_pixels) {
                return {oi::StatusCode::kInternal,
                        "output 'anomaly_map' element count mismatch: expected " +
                            std::to_string(expected_pixels) + ", got " +
                            std::to_string(map_tensor->data.size())};
            }

            // 分数或热力图含 NaN / Inf 说明模型输出异常，绝不能静默判 PASS。
            const float score_f = score_tensor->data[0];
            if (!std::isfinite(score_f)) {
                return {oi::StatusCode::kInternal, "model returned non-finite anomaly score"};
            }
            for (float v : map_tensor->data) {
                if (!std::isfinite(v)) {
                    return {oi::StatusCode::kInternal,
                            "model returned non-finite value in anomaly_map"};
                }
            }

            // 每次为热力图分配独立缓冲区，确保下游持有的上一次热力图不会被本次 run() 改写。
            const int h_int = static_cast<int>(map_h);
            const int w_int = static_cast<int>(map_w);
            oi::Image heatmap = oi::Image::allocate(w_int, h_int, 1, oi::PixelDepth::kF32);
            const std::size_t row_bytes = static_cast<std::size_t>(w_int) * sizeof(float);
            const float* src_map = map_tensor->data.data();
            for (int y = 0; y < h_int; ++y) {
                std::memcpy(heatmap.data.get() + static_cast<std::size_t>(y) * heatmap.stride,
                            src_map + static_cast<std::size_t>(y) * static_cast<std::size_t>(w_int),
                            row_bytes);
            }

            const double score_d = static_cast<double>(score_f);
            oi::AnomalyResult result;
            result.score = score_f;
            result.heatmap = std::move(heatmap);

            oi::Measurement meas;
            meas.name = "anomaly_score";
            meas.value = score_d;
            meas.unit = "";
            meas.lower = 0.0;
            meas.upper = threshold_;
            meas.verdict = (score_d > threshold_) ? oi::Verdict::kFail : oi::Verdict::kPass;

            std::vector<oi::Measurement> measurements;
            measurements.push_back(std::move(meas));

            ctx.set(output_keys[0], std::move(result));
            ctx.set(output_keys[1], score_d);
            ctx.set(output_keys[2], std::move(measurements));
            return oi::Status::Ok();
        } catch (const std::exception& e) {
            return {oi::StatusCode::kInternal, e.what()};
        } catch (...) {
            return {oi::StatusCode::kInternal, "unknown exception in anomaly.dinomaly::run"};
        }
    }

private:
    const oi::Registry* host_registry_ = nullptr;
    bool initialized_ = false;
    double threshold_ = 0.5;
    std::size_t score_index_ = 0;
    std::size_t map_index_ = 0;
    std::int64_t expected_map_h_ = -1;
    std::int64_t expected_map_w_ = -1;
    std::unique_ptr<oi::IInferenceBackend> backend_;

    // 预分配缓冲区与预处理器，热路径复用。
    oi::ModelInputPreprocessor preprocessor_;
    std::vector<oi::Tensor> input_tensors_;
    std::vector<oi::Tensor> output_tensors_;
};

std::unique_ptr<oi::IOperator> createOperator() { return std::make_unique<AnomalyDinomalyOp>(); }

}  // namespace

OI_PLUGIN_EXPORT int oi_plugin_abi_version() { return OI_PLUGIN_ABI_VERSION; }

OI_PLUGIN_EXPORT void oi_register_plugin(oi::Registry* r, oi::Status* s) {
    *s = r->add(&createOperator);
}
