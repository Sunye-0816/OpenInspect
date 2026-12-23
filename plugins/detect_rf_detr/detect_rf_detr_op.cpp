// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// RF-DETR 目标检测算子 detect.rf_detr：通过宿主注册表获取推理后端（不直接依赖 ONNX Runtime），
// 复用 rf_detr_common 完成参数解析、model.json 与许可证校验、张量核对、选查询与框换算。
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "oi/inference.h"
#include "oi/model_input.h"
#include "oi/model_meta.h"
#include "rf_detr_common.h"

namespace oi_rf_detr {
namespace {

constexpr char kOpName[] = "detect.rf_detr";
constexpr char kOpVersion[] = "0.2.0";
constexpr char kArchPrefix[] = "rf-detr-";

class DetectRfDetrOp : public oi::IOperator {
public:
    oi::OperatorInfo info() const override {
        oi::OperatorInfo i;
        i.name = kOpName;
        i.label = "目标检测（RF-DETR）";
        i.version = kOpVersion;
        i.license = kPluginLicense;
        i.summary =
            "Run an exported RF-DETR object detection model via the host inference backend. "
            "Reads model.json next to model_path, preprocesses U8/U16/F32 images per "
            "docs/ARCHITECTURE.md, and decodes top-K sigmoid scores strictly above "
            "score_threshold (dropping empty class slots). Outputs Region::Kind::kRect boxes in "
            "OpenInspect pixel-center coordinates: normalized (cx, cy, w, h) is scaled to source "
            "(x1, y1, x2, y2), clamped to [0, width] x [0, height], then converted via "
            "cx = (x1 + x2) / 2 - 0.5, cy = (y1 + y2) / 2 - 0.5, width = x2 - x1, height = y2 - y1";
        i.inputs = {{"image", "Image", "图像"}};
        i.outputs = {{"detections", "std::vector<Detection>", "检测结果"},
                     {"count", "std::int64_t", "个数"}};
        i.params = commonParams();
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

            CommonParams common;
            oi::Status st = parseCommonParams(params, &common);
            if (!st.ok()) return st;

            oi::ModelMeta meta;
            std::string meta_path;
            st = loadAndCheckModelMeta(common.model_path, "detect", kArchPrefix, &meta, &meta_path);
            if (!st.ok()) return st;

            std::unique_ptr<oi::IInferenceBackend> backend;
            st = createAndLoadBackend(registry, kOpName, common, meta_path, &backend);
            if (!st.ok()) return st;

            std::string input_name;
            st = validateInputTensor(backend->inputs(), meta, &input_name);
            if (!st.ok()) return st;

            DetsLabelsBinding binding;
            st = validateDetsLabelsOutputs(backend->outputs(), meta.classes.size(), 2, &binding);
            if (!st.ok()) return st;

            // 预分配输入张量、预处理中间缓冲、输出张量与候选缓冲区，避免 run() 反复分配内存。
            input_tensors_.resize(1);
            st = preprocessor_.init(meta, input_name, &input_tensors_[0]);
            if (!st.ok()) return st;

            output_tensors_.resize(2);
            output_tensors_[binding.dets_index].name = "dets";
            output_tensors_[binding.dets_index].shape.reserve(3);
            output_tensors_[binding.dets_index].data.reserve(binding.num_queries * 4);
            output_tensors_[binding.labels_index].name = "labels";
            output_tensors_[binding.labels_index].shape.reserve(3);
            output_tensors_[binding.labels_index].data.reserve(binding.num_queries *
                                                               binding.num_classes);

            candidates_.clear();
            candidates_.reserve(
                std::min<std::size_t>(binding.num_queries * binding.num_classes, 65536));
            selected_.clear();
            selected_.reserve(binding.num_queries);

            meta_ = std::move(meta);
            score_threshold_ = common.score_threshold;
            effective_max_detections_ =
                common.max_detections > 0
                    ? static_cast<std::size_t>(common.max_detections)
                    : static_cast<std::size_t>(std::max(0, meta_.max_detections));
            binding_ = binding;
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

            const oi::Status pre_st = preprocessor_.preprocess(*image, &input_tensors_[0]);
            if (!pre_st.ok()) return pre_st;

            const oi::Status infer_st = backend_->infer(input_tensors_, &output_tensors_);
            if (!infer_st.ok()) return infer_st;

            if (output_tensors_.size() != 2) {
                return {oi::StatusCode::kInternal, "inference backend returned unexpected outputs"};
            }
            const oi::Tensor& dets_tensor = output_tensors_[binding_.dets_index];
            const oi::Tensor& labels_tensor = output_tensors_[binding_.labels_index];
            if (dets_tensor.data.size() != binding_.num_queries * 4 ||
                labels_tensor.data.size() != binding_.num_queries * binding_.num_classes) {
                return {oi::StatusCode::kInternal,
                        "inference backend returned output tensor with unexpected element count"};
            }

            selectQueries(labels_tensor.data, binding_.num_queries, binding_.num_classes,
                          meta_.classes, score_threshold_, effective_max_detections_, &candidates_,
                          &selected_);

            std::vector<oi::Detection> detections;
            detections.reserve(selected_.size());
            for (const SelectedQuery& item : selected_) {
                oi::Detection det;
                det.class_id = item.class_id;
                det.class_name = meta_.classes[static_cast<std::size_t>(item.class_id)];
                det.confidence = item.score;
                det.box = decodeBox(dets_tensor.data.data(), item.query_index, image->width,
                                    image->height);
                detections.push_back(std::move(det));
            }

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
    const oi::Registry* host_registry_ = nullptr;
    bool initialized_ = false;
    oi::ModelMeta meta_;
    double score_threshold_ = 0.5;
    std::size_t effective_max_detections_ = 0;
    DetsLabelsBinding binding_;
    std::unique_ptr<oi::IInferenceBackend> backend_;

    // 预分配缓冲区与预处理器，热路径复用。
    oi::ModelInputPreprocessor preprocessor_;
    std::vector<oi::Tensor> input_tensors_;
    std::vector<oi::Tensor> output_tensors_;
    std::vector<Candidate> candidates_;
    std::vector<SelectedQuery> selected_;
};

}  // namespace

std::unique_ptr<oi::IOperator> createDetectRfDetr() { return std::make_unique<DetectRfDetrOp>(); }

}  // namespace oi_rf_detr
