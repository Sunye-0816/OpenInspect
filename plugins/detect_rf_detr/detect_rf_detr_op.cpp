// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// RF-DETR 目标检测插件 detect.rf_detr：通过宿主注册表获取推理后端（不直接依赖 ONNX Runtime），
// 按 docs/ARCHITECTURE.md 的 model.json 约定预处理图像并按 rfdetr PostProcess 规则解码检测框。
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <memory>
#include <opencv2/imgproc.hpp>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "oi/cv_bridge.h"
#include "oi/inference.h"
#include "oi/license_policy.h"
#include "oi/model_meta.h"
#include "oi/plugin_api.h"

namespace fs = std::filesystem;

namespace {

constexpr char kOpName[] = "detect.rf_detr";
constexpr char kOpVersion[] = "0.1.0";
// OpenCV 在 macOS 和 Linux 上静态链接并携带 zlib，与 measure.caliper 保持一致。
constexpr char kOpLicense[] = "Apache-2.0 AND Zlib";
constexpr char kArchPrefix[] = "rf-detr-";
constexpr std::size_t kArchPrefixLen = sizeof(kArchPrefix) - 1;
constexpr std::int64_t kMaxDetectionsCap = 1000000;

struct Candidate {
    float score = 0.0f;
    std::size_t flat_idx = 0;  // q * C + c
};

inline float stableSigmoid(float x) {
    if (x >= 0.0f) {
        const float z = std::exp(-x);
        return 1.0f / (1.0f + z);
    }
    const float z = std::exp(x);
    return z / (1.0f + z);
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

class DetectRfDetrOp : public oi::IOperator {
public:
    oi::OperatorInfo info() const override {
        oi::OperatorInfo i;
        i.name = kOpName;
        i.version = kOpVersion;
        i.license = kOpLicense;
        i.summary =
            "Run an exported RF-DETR object detection model via the host inference backend. "
            "Reads model.json next to model_path, preprocesses U8/U16/F32 images per "
            "docs/ARCHITECTURE.md, and decodes top-K sigmoid scores strictly above "
            "score_threshold (dropping empty class slots). Outputs Region::Kind::kRect boxes in "
            "OpenInspect pixel-center coordinates: normalized (cx, cy, w, h) is scaled to source "
            "(x1, y1, x2, y2), clamped to [0, width] x [0, height], then converted via "
            "cx = (x1 + x2) / 2 - 0.5, cy = (y1 + y2) / 2 - 0.5, width = x2 - x1, height = y2 - y1";
        i.inputs = {{"image", "Image"}};
        i.outputs = {{"detections", "std::vector<Detection>"}, {"count", "std::int64_t"}};
        i.params = {
            {"model_path",
             "Path to model.onnx (model.json is loaded from the same directory; relative paths "
             "are resolved against the flow file)",
             std::string(), 0, 0},
            {"backend", "Inference backend name passed to Registry::createBackend",
             std::string("auto"), 0, 0},
            {"score_threshold", "Keep detections with sigmoid score strictly greater than this",
             0.5, 0.0, 1.0},
            {"max_detections",
             "Top-K query/class pairs selected before thresholding (0 uses model.json value)",
             std::int64_t{0}, 0.0, static_cast<double>(kMaxDetectionsCap)},
        };
        return i;
    }

    void setHost(const oi::HostServices& host) override { host_registry_ = host.registry; }

    oi::Status init(const oi::Params& params) override {
        try {
            // 注册表只保证在 init() 返回前有效，取出后立即清空成员指针。
            const oi::Registry* registry = host_registry_;
            host_registry_ = nullptr;
            initialized_ = false;
            backend_.reset();

            std::string model_path;
            std::string backend_name;
            double score_threshold = 0.5;
            std::int64_t max_detections_param = 0;

            oi::Status st = readStringParam(params, "model_path", true, "", &model_path);
            if (!st.ok()) return st;
            st = readStringParam(params, "backend", false, "auto", &backend_name);
            if (!st.ok()) return st;
            if (backend_name.empty()) {
                return {oi::StatusCode::kInvalidArgument, "parameter 'backend' must not be empty"};
            }
            st = readDoubleParam(params, "score_threshold", 0.5, 0.0, 1.0, &score_threshold);
            if (!st.ok()) return st;
            st = readIntParam(params, "max_detections", 0, 0, kMaxDetectionsCap,
                              &max_detections_param);
            if (!st.ok()) return st;

            const fs::path onnx_path = fs::u8path(model_path);
            const fs::path meta_path = onnx_path.parent_path() / "model.json";
            oi::ModelMeta meta;
            st = oi::loadModelMetaFile(meta_path.u8string(), &meta);
            if (!st.ok()) return st;

            if (meta.task != "detect") {
                return {oi::StatusCode::kInvalidArgument,
                        "model.json task must be \"detect\", got \"" + meta.task + "\""};
            }
            if (meta.architecture.size() <= kArchPrefixLen ||
                meta.architecture.rfind(kArchPrefix, 0) != 0) {
                return {oi::StatusCode::kInvalidArgument,
                        "model.json architecture must start with \"rf-detr-\", got \"" +
                            meta.architecture + "\""};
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

            if (registry == nullptr) {
                return {oi::StatusCode::kFailedPrecondition,
                        "detect.rf_detr needs a host registry (call setHost or run inside "
                        "oi::Flow)"};
            }

            std::unique_ptr<oi::IInferenceBackend> backend;
            st = registry->createBackend(backend_name, &backend);
            if (!st.ok()) return st;

            oi::ModelSpec spec;
            spec.onnx_path = model_path;
            spec.meta_path = meta_path.u8string();
            st = backend->load(spec);
            if (!st.ok()) return st;

            // 核对后端报告的输入张量形状：[1 或 -1, C_in, H, W]。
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

            // 核对后端报告的输出张量：正好是 dets [1, Q, 4] 和 labels [1, Q, C]（不依赖顺序）。
            const auto backend_outputs = backend->outputs();
            if (backend_outputs.size() != 2) {
                return {oi::StatusCode::kInvalidArgument,
                        "expected 2 model outputs ('dets' and 'labels'), backend reported " +
                            std::to_string(backend_outputs.size())};
            }
            int dets_idx = -1;
            int labels_idx = -1;
            for (int idx = 0; idx < 2; ++idx) {
                if (backend_outputs[idx].name == "dets") {
                    dets_idx = idx;
                } else if (backend_outputs[idx].name == "labels") {
                    labels_idx = idx;
                }
            }
            if (dets_idx < 0 || labels_idx < 0) {
                return {oi::StatusCode::kInvalidArgument,
                        "expected model outputs named 'dets' and 'labels', got '" +
                            backend_outputs[0].name + "' and '" + backend_outputs[1].name + "'"};
            }

            const auto& dets_desc = backend_outputs[dets_idx];
            const auto& labels_desc = backend_outputs[labels_idx];
            if (dets_desc.shape.size() != 3 || dets_desc.shape[0] != 1 || dets_desc.shape[1] <= 0 ||
                dets_desc.shape[2] != 4) {
                return {oi::StatusCode::kInvalidArgument,
                        "output 'dets' shape mismatch: expected [1, Q, 4], got " +
                            formatShape(dets_desc.shape)};
            }
            const std::int64_t expected_classes = static_cast<std::int64_t>(meta.classes.size());
            if (labels_desc.shape.size() != 3 || labels_desc.shape[0] != 1 ||
                labels_desc.shape[1] != dets_desc.shape[1] ||
                labels_desc.shape[2] != expected_classes) {
                return {oi::StatusCode::kInvalidArgument,
                        "output 'labels' shape mismatch: expected [1, " +
                            std::to_string(dets_desc.shape[1]) + ", " +
                            std::to_string(expected_classes) + "], got " +
                            formatShape(labels_desc.shape)};
            }

            const std::size_t num_queries = static_cast<std::size_t>(dets_desc.shape[1]);
            const std::size_t num_classes = static_cast<std::size_t>(labels_desc.shape[2]);

            // 预分配输入张量、输出张量、中间缩放图像与候选缓冲区，避免 run() 反复分配内存。
            input_tensors_.resize(1);
            input_tensors_[0].name = in_desc.name;
            input_tensors_[0].shape = expected_in;
            input_tensors_[0].data.resize(static_cast<std::size_t>(meta.input_channels) *
                                          static_cast<std::size_t>(meta.input_height) *
                                          static_cast<std::size_t>(meta.input_width));

            output_tensors_.resize(2);
            output_tensors_[dets_idx].name = "dets";
            output_tensors_[dets_idx].shape.reserve(3);
            output_tensors_[dets_idx].data.reserve(num_queries * 4);
            output_tensors_[labels_idx].name = "labels";
            output_tensors_[labels_idx].shape.reserve(3);
            output_tensors_[labels_idx].data.reserve(num_queries * num_classes);

            resized_buf_.create(meta.input_height, meta.input_width,
                                CV_MAKETYPE(CV_32F, meta.input_channels));
            candidates_.clear();
            candidates_.reserve(std::min<std::size_t>(num_queries * num_classes, 65536));

            meta_ = std::move(meta);
            mean_f_.resize(meta_.mean.size());
            std_f_.resize(meta_.stddev.size());
            for (std::size_t c = 0; c < meta_.mean.size(); ++c) {
                mean_f_[c] = static_cast<float>(meta_.mean[c]);
                std_f_[c] = static_cast<float>(meta_.stddev[c]);
            }
            score_threshold_ = score_threshold;
            effective_max_detections_ =
                max_detections_param > 0
                    ? static_cast<std::size_t>(max_detections_param)
                    : static_cast<std::size_t>(std::max(0, meta_.max_detections));
            dets_index_ = static_cast<std::size_t>(dets_idx);
            labels_index_ = static_cast<std::size_t>(labels_idx);
            num_queries_ = num_queries;
            num_classes_ = num_classes;
            backend_ = std::move(backend);
            initialized_ = true;
            return oi::Status::Ok();
        } catch (const std::exception& e) {
            return {oi::StatusCode::kInternal, e.what()};
        } catch (...) {
            return {oi::StatusCode::kInternal, "unknown exception in detect.rf_detr::init"};
        }
    }

    oi::Status run(oi::Context& ctx, const std::vector<std::string>& input_keys,
                   const std::vector<std::string>& output_keys) override {
        try {
            if (!initialized_ || !backend_) {
                return {oi::StatusCode::kFailedPrecondition, "detect.rf_detr is not initialized"};
            }
            if (input_keys.size() != 1 || output_keys.size() != 2) {
                return {oi::StatusCode::kInvalidArgument,
                        "detect.rf_detr expects 1 input key and 2 output keys"};
            }
            const oi::Image* image = ctx.get<oi::Image>(input_keys[0]);
            if (image == nullptr || image->empty()) {
                return {oi::StatusCode::kInvalidArgument, "input image is missing or empty"};
            }
            if (image->channels != 1 && image->channels != 3 && image->channels != 4) {
                return {oi::StatusCode::kInvalidArgument,
                        "unsupported image channel count: " + std::to_string(image->channels) +
                            " (expected 1, 3, or 4)"};
            }
            if (image->depth != oi::PixelDepth::kU8 && image->depth != oi::PixelDepth::kU16 &&
                image->depth != oi::PixelDepth::kF32) {
                return {oi::StatusCode::kInvalidArgument, "unsupported image pixel depth"};
            }

            preprocess(*image);

            const oi::Status infer_st = backend_->infer(input_tensors_, &output_tensors_);
            if (!infer_st.ok()) return infer_st;

            if (output_tensors_.size() != 2) {
                return {oi::StatusCode::kInternal, "inference backend returned unexpected outputs"};
            }
            const oi::Tensor& dets_tensor = output_tensors_[dets_index_];
            const oi::Tensor& labels_tensor = output_tensors_[labels_index_];
            if (dets_tensor.data.size() != num_queries_ * 4 ||
                labels_tensor.data.size() != num_queries_ * num_classes_) {
                return {oi::StatusCode::kInternal,
                        "inference backend returned output tensor with unexpected element count"};
            }

            std::vector<oi::Detection> detections;
            decode(dets_tensor.data, labels_tensor.data, image->width, image->height, &detections);

            ctx.set(output_keys[1], static_cast<std::int64_t>(detections.size()));
            ctx.set(output_keys[0], std::move(detections));
            return oi::Status::Ok();
        } catch (const std::exception& e) {
            return {oi::StatusCode::kInternal, e.what()};
        } catch (...) {
            return {oi::StatusCode::kInternal, "unknown exception in detect.rf_detr::run"};
        }
    }

private:
    // 按 docs/ARCHITECTURE.md“模型元数据 model.json”的 4 步预处理，并复用成员缓冲区。
    void preprocess(const oi::Image& image) {
        const cv::Mat src = oi::toMat(image);

        // 第 1 步：像素值换算到 0~1 的 float32。
        cv::Mat float_view;
        if (image.depth == oi::PixelDepth::kU8) {
            float_buf_.create(src.rows, src.cols, CV_MAKETYPE(CV_32F, src.channels()));
            src.convertTo(float_buf_, CV_32F, 1.0 / 255.0);
            float_view = float_buf_;
        } else if (image.depth == oi::PixelDepth::kU16) {
            // U16 先整除 257 变为 8 位，再除以 255（与 rfdetr 读 16 位图的做法一致）。
            float_buf_.create(src.rows, src.cols, CV_MAKETYPE(CV_32F, src.channels()));
            const int n = src.cols * src.channels();
            for (int y = 0; y < src.rows; ++y) {
                const auto* src_row = src.ptr<std::uint16_t>(y);
                float* dst_row = float_buf_.ptr<float>(y);
                for (int x = 0; x < n; ++x) {
                    dst_row[x] = static_cast<float>(src_row[x] / 257u) / 255.0f;
                }
            }
            float_view = float_buf_;
        } else {
            float_view = src;
        }

        // 第 2 步：通道顺序与通道数转换（oi::Image 3/4 通道为 BGR/BGRA）。
        cv::Mat channel_view;
        const int src_ch = image.channels;
        if (meta_.color == "rgb") {
            if (src_ch == 1) {
                cv::cvtColor(float_view, channel_buf_, cv::COLOR_GRAY2RGB);
                channel_view = channel_buf_;
            } else if (src_ch == 3) {
                cv::cvtColor(float_view, channel_buf_, cv::COLOR_BGR2RGB);
                channel_view = channel_buf_;
            } else {
                cv::cvtColor(float_view, channel_buf_, cv::COLOR_BGRA2RGB);
                channel_view = channel_buf_;
            }
        } else if (meta_.color == "bgr") {
            if (src_ch == 1) {
                cv::cvtColor(float_view, channel_buf_, cv::COLOR_GRAY2BGR);
                channel_view = channel_buf_;
            } else if (src_ch == 3) {
                channel_view = float_view;
            } else {
                cv::cvtColor(float_view, channel_buf_, cv::COLOR_BGRA2BGR);
                channel_view = channel_buf_;
            }
        } else {
            // gray（1 通道）
            if (src_ch == 1) {
                channel_view = float_view;
            } else if (src_ch == 3) {
                cv::cvtColor(float_view, channel_buf_, cv::COLOR_BGR2GRAY);
                channel_view = channel_buf_;
            } else {
                cv::cvtColor(float_view, channel_buf_, cv::COLOR_BGRA2GRAY);
                channel_view = channel_buf_;
            }
        }

        // 第 3 步：stretch 双线性缩放（像素中心对齐、不做抗锯齿）。
        cv::Mat resized_view;
        if (channel_view.cols == meta_.input_width && channel_view.rows == meta_.input_height) {
            resized_view = channel_view;
        } else {
            cv::resize(channel_view, resized_buf_, cv::Size(meta_.input_width, meta_.input_height),
                       0.0, 0.0, cv::INTER_LINEAR);
            resized_view = resized_buf_;
        }

        // 第 4 步：按通道算 (x - mean[c]) / std[c]，排成 NCHW 的 float32。
        const int H = meta_.input_height;
        const int W = meta_.input_width;
        const std::size_t hw = static_cast<std::size_t>(H) * static_cast<std::size_t>(W);
        float* dst = input_tensors_[0].data.data();

        if (meta_.input_channels == 1) {
            const float m0 = mean_f_[0];
            const float s0 = std_f_[0];
            for (int y = 0; y < H; ++y) {
                const float* row = resized_view.ptr<float>(y);
                float* out_row = dst + static_cast<std::size_t>(y) * static_cast<std::size_t>(W);
                for (int x = 0; x < W; ++x) out_row[x] = (row[x] - m0) / s0;
            }
        } else {
            float* dst0 = dst;
            float* dst1 = dst0 + hw;
            float* dst2 = dst1 + hw;
            const float m0 = mean_f_[0];
            const float m1 = mean_f_[1];
            const float m2 = mean_f_[2];
            const float s0 = std_f_[0];
            const float s1 = std_f_[1];
            const float s2 = std_f_[2];
            for (int y = 0; y < H; ++y) {
                const float* row = resized_view.ptr<float>(y);
                const std::size_t row_off =
                    static_cast<std::size_t>(y) * static_cast<std::size_t>(W);
                for (int x = 0; x < W; ++x) {
                    const int idx = x * 3;
                    dst0[row_off + static_cast<std::size_t>(x)] = (row[idx + 0] - m0) / s0;
                    dst1[row_off + static_cast<std::size_t>(x)] = (row[idx + 1] - m1) / s1;
                    dst2[row_off + static_cast<std::size_t>(x)] = (row[idx + 2] - m2) / s2;
                }
            }
        }
    }

    // 与 rfdetr PostProcess 一致的解码：先筛严格大于阈值，按 (得分降序, 展平下标升序) 取前 K，
    // 最后丢弃空类别槽位，并换算为 OpenInspect 像素中心坐标的 kRect。
    void decode(const std::vector<float>& dets_data, const std::vector<float>& labels_data,
                int image_width, int image_height, std::vector<oi::Detection>* out) {
        candidates_.clear();
        const std::size_t total_pairs = num_queries_ * num_classes_;
        for (std::size_t idx = 0; idx < total_pairs; ++idx) {
            const float score = stableSigmoid(labels_data[idx]);
            if (static_cast<double>(score) > score_threshold_) {
                candidates_.push_back({score, idx});
            }
        }

        const auto cmp = [](const Candidate& a, const Candidate& b) {
            if (a.score != b.score) return a.score > b.score;
            return a.flat_idx < b.flat_idx;
        };
        const std::size_t keep =
            (effective_max_detections_ > 0 && effective_max_detections_ < candidates_.size())
                ? effective_max_detections_
                : candidates_.size();
        if (keep < candidates_.size()) {
            std::partial_sort(candidates_.begin(),
                              candidates_.begin() + static_cast<std::ptrdiff_t>(keep),
                              candidates_.end(), cmp);
            candidates_.resize(keep);
        } else {
            std::sort(candidates_.begin(), candidates_.end(), cmp);
        }

        out->clear();
        out->reserve(candidates_.size());
        const double img_w = static_cast<double>(image_width);
        const double img_h = static_cast<double>(image_height);
        for (const Candidate& cand : candidates_) {
            const std::size_t q = cand.flat_idx / num_classes_;
            const std::size_t c = cand.flat_idx % num_classes_;
            const std::string& class_name = meta_.classes[c];
            if (class_name.empty()) continue;

            const float* box = dets_data.data() + q * 4;
            const double cx_n = static_cast<double>(box[0]);
            const double cy_n = static_cast<double>(box[1]);
            const double w_n = static_cast<double>(box[2]);
            const double h_n = static_cast<double>(box[3]);

            const double x1 = std::clamp((cx_n - w_n * 0.5) * img_w, 0.0, img_w);
            const double y1 = std::clamp((cy_n - h_n * 0.5) * img_h, 0.0, img_h);
            const double x2 = std::clamp((cx_n + w_n * 0.5) * img_w, 0.0, img_w);
            const double y2 = std::clamp((cy_n + h_n * 0.5) * img_h, 0.0, img_h);

            oi::Detection det;
            det.class_id = static_cast<int>(c);
            det.class_name = class_name;
            det.confidence = cand.score;
            det.box.kind = oi::Region::Kind::kRect;
            det.box.cx = (x1 + x2) * 0.5 - 0.5;
            det.box.cy = (y1 + y2) * 0.5 - 0.5;
            det.box.width = x2 - x1;
            det.box.height = y2 - y1;
            det.box.angle_deg = 0.0;
            out->push_back(std::move(det));
        }
    }

    const oi::Registry* host_registry_ = nullptr;
    bool initialized_ = false;
    oi::ModelMeta meta_;
    std::vector<float> mean_f_;
    std::vector<float> std_f_;
    double score_threshold_ = 0.5;
    std::size_t effective_max_detections_ = 0;
    std::size_t dets_index_ = 0;
    std::size_t labels_index_ = 1;
    std::size_t num_queries_ = 0;
    std::size_t num_classes_ = 0;
    std::unique_ptr<oi::IInferenceBackend> backend_;

    // 预分配缓冲区，热路径复用。
    std::vector<oi::Tensor> input_tensors_;
    std::vector<oi::Tensor> output_tensors_;
    cv::Mat float_buf_;
    cv::Mat channel_buf_;
    cv::Mat resized_buf_;
    std::vector<Candidate> candidates_;
};

std::unique_ptr<oi::IOperator> createOperator() { return std::make_unique<DetectRfDetrOp>(); }

}  // namespace

OI_PLUGIN_EXPORT int oi_plugin_abi_version() { return OI_PLUGIN_ABI_VERSION; }

OI_PLUGIN_EXPORT void oi_register_plugin(oi::Registry* r, oi::Status* s) {
    *s = r->add(&createOperator);
}
