// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// RF-DETR-Seg 实例分割算子 segment.rf_detr：通过宿主注册表获取推理后端（不直接依赖
// ONNX Runtime），复用 rf_detr_common 完成参数解析、model.json 与许可证校验、input/dets/labels
// 核对、选查询与框换算；对保留查询的 M x M 掩膜 logits 在局部包围盒内按 INTER_LINEAR 坐标做
// 两遍一维双线性插值（不放大整张图、不按框裁剪），收紧写出 U8 0/255 掩膜与 RETR_CCOMP 轮廓。
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <memory>
#include <opencv2/imgproc.hpp>
#include <string>
#include <utility>
#include <vector>

#include "oi/inference.h"
#include "oi/model_input.h"
#include "oi/model_meta.h"
#include "rf_detr_common.h"

namespace oi_rf_detr {
namespace {

constexpr char kOpName[] = "segment.rf_detr";
constexpr char kOpVersion[] = "0.1.0";
constexpr char kSegArchPrefix[] = "rf-detr-seg-";
constexpr std::int64_t kMaxMaskDim = 16384;
constexpr std::size_t kMaxContourPoints = 512;

// 预计算单个维度上 INTER_LINEAR（align_corners=False）的格子下标和权重：
// 原图像素 p 对应格子坐标 (p + 0.5) * M / L - 0.5，越界取边缘格子。
void fillLinearTable(int roi_start, int roi_len, int src_dim, int mask_dim, std::vector<int>* idx0,
                     std::vector<int>* idx1, std::vector<float>* w1) {
    idx0->resize(static_cast<std::size_t>(roi_len));
    idx1->resize(static_cast<std::size_t>(roi_len));
    w1->resize(static_cast<std::size_t>(roi_len));

    const double scale = static_cast<double>(mask_dim) / static_cast<double>(src_dim);
    const int max_g = mask_dim - 1;
    const double max_g_d = static_cast<double>(max_g);
    for (int i = 0; i < roi_len; ++i) {
        const double s = (static_cast<double>(roi_start + i) + 0.5) * scale - 0.5;
        if (s <= 0.0) {
            (*idx0)[static_cast<std::size_t>(i)] = 0;
            (*idx1)[static_cast<std::size_t>(i)] = 0;
            (*w1)[static_cast<std::size_t>(i)] = 0.0f;
        } else if (s >= max_g_d) {
            (*idx0)[static_cast<std::size_t>(i)] = max_g;
            (*idx1)[static_cast<std::size_t>(i)] = max_g;
            (*w1)[static_cast<std::size_t>(i)] = 0.0f;
        } else {
            const int g0 = static_cast<int>(std::floor(s));
            (*idx0)[static_cast<std::size_t>(i)] = g0;
            (*idx1)[static_cast<std::size_t>(i)] = g0 + 1;
            (*w1)[static_cast<std::size_t>(i)] = static_cast<float>(s - static_cast<double>(g0));
        }
    }
}

class SegmentRfDetrOp : public oi::IOperator {
public:
    oi::OperatorInfo info() const override {
        oi::OperatorInfo i;
        i.name = kOpName;
        i.label = "实例分割（RF-DETR-Seg）";
        i.version = kOpVersion;
        i.license = kPluginLicense;
        i.summary =
            "Run an exported RF-DETR-Seg instance segmentation model via the host inference "
            "backend. Reads model.json next to model_path, preprocesses U8/U16/F32 images per "
            "docs/ARCHITECTURE.md, and decodes top-K sigmoid scores strictly above "
            "score_threshold (dropping empty class slots). Outputs Region::Kind::kRect boxes in "
            "OpenInspect pixel-center coordinates: normalized (cx, cy, w, h) scaled to source "
            "(x1, y1, x2, y2), clamped to [0, W] x [0, H], then cx = (x1 + x2) / 2 - 0.5, "
            "cy = (y1 + y2) / 2 - 0.5, width = x2 - x1, height = y2 - y1. Each detection carries "
            "a cropped U8 0/255 mask (mask(u, v) maps to source pixel (mask_x + u, mask_y + v), "
            "bilinearly upsampled from M x M logits with align_corners=False / INTER_LINEAR and "
            "thresholded at > 0 without clipping to box; empty if no foreground pixel) and "
            "RETR_CCOMP contours (outer boundaries and holes, even-odd fill) in source "
            "pixel-center coordinates, simplified by contour_tolerance_px and capped at 512 "
            "points per contour. Note: RF-DETR-Seg mask grid is coarse (M = R / 4, e.g. 108 x 108 "
            "for seg-medium, ~23 x 19 source pixels per cell on a 5 MP image), suited for "
            "localization, shape, and area estimation rather than sub-pixel dimensional metrology";
        i.inputs = {{"image", "Image", "图像"}};
        i.outputs = {{"detections", "std::vector<Detection>", "检测结果"},
                     {"count", "std::int64_t", "个数"}};
        i.params = commonParams();
        i.params.push_back(makeAdvancedParam(
            {"contour_tolerance_px",
             "Douglas-Peucker contour simplification tolerance in pixels (0 disables "
             "simplification unless a contour exceeds 512 points; does not affect mask)",
             2.0, 0.0, 50.0, "轮廓简化容差", "px"}));
        return i;
    }

    void setHost(const oi::HostServices& host) override {
        host_registry_ = host.registry;
        host_previous_ = host.previous;
    }

    oi::Status init(const oi::Params& params) override {
        try {
            // 宿主指针只保证在 init() 返回前有效，取出后立即清空成员指针。
            const oi::Registry* registry = host_registry_;
            const oi::IOperator* previous = host_previous_;
            host_registry_ = nullptr;
            host_previous_ = nullptr;
            initialized_ = false;
            model_.reset();

            CommonParams common;
            oi::Status st = parseCommonParams(params, &common);
            if (!st.ok()) return st;

            double contour_tolerance_px = 2.0;
            st = readDoubleParam(params, "contour_tolerance_px", 2.0, 0.0, 50.0,
                                 &contour_tolerance_px);
            if (!st.ok()) return st;

            const ModelLoadKey key{common.model_path, common.backend_name, common.device,
                                   common.precision};
            std::shared_ptr<const LoadedModel> loaded;
            if (const auto* prev = dynamic_cast<const SegmentRfDetrOp*>(previous)) {
                // 旧实例可能正在另一线程 run()，只读它 init() 后不再变的 model_ 共享指针。
                const std::shared_ptr<const LoadedModel> prev_model = prev->model_;
                if (prev_model && prev_model->key == key) {
                    loaded = prev_model;
                }
            }

            if (!loaded) {
                auto fresh = std::make_shared<LoadedModel>();
                fresh->key = key;
                std::string meta_path;
                st = loadAndCheckModelMeta(common.model_path, "segment", {kSegArchPrefix},
                                           &fresh->meta, &meta_path);
                if (!st.ok()) return st;

                std::unique_ptr<oi::IInferenceBackend> backend;
                st = createAndLoadBackend(registry, kOpName, common, meta_path, &backend);
                if (!st.ok()) return st;

                fresh->inputs = backend->inputs();
                fresh->outputs = backend->outputs();
                st = validateInputTensor(fresh->inputs, fresh->meta, &fresh->input_name);
                if (!st.ok()) return st;

                st = validateDetsLabelsOutputs(fresh->outputs, fresh->meta.classes.size(), 3,
                                               &fresh->binding);
                if (!st.ok()) return st;

                // 单独核对第 3 个输出张量 masks：[1, Q, Mh, Mw]，Mh/Mw > 0 且 Q 与 dets 一致。
                std::size_t masks_idx = 0;
                for (std::size_t idx = 0; idx < 3; ++idx) {
                    if (idx != fresh->binding.dets_index && idx != fresh->binding.labels_index) {
                        masks_idx = idx;
                        break;
                    }
                }
                const auto& masks_desc = fresh->outputs[masks_idx];
                if (masks_desc.name != "masks") {
                    return {
                        oi::StatusCode::kInvalidArgument,
                        "expected third model output named 'masks', got '" + masks_desc.name + "'"};
                }
                if (masks_desc.shape.size() != 4 || masks_desc.shape[0] != 1 ||
                    masks_desc.shape[1] != static_cast<std::int64_t>(fresh->binding.num_queries) ||
                    masks_desc.shape[2] <= 0 || masks_desc.shape[3] <= 0 ||
                    masks_desc.shape[2] > kMaxMaskDim || masks_desc.shape[3] > kMaxMaskDim) {
                    return {oi::StatusCode::kInvalidArgument,
                            "output 'masks' shape mismatch: expected [1, " +
                                std::to_string(fresh->binding.num_queries) +
                                ", Mh, Mw] with positive Mh/Mw, "
                                "got " +
                                formatShape(masks_desc.shape)};
                }

                fresh->masks_index = masks_idx;
                fresh->mask_height = static_cast<int>(masks_desc.shape[2]);
                fresh->mask_width = static_cast<int>(masks_desc.shape[3]);
                fresh->mask_plane_size = static_cast<std::size_t>(fresh->mask_height) *
                                         static_cast<std::size_t>(fresh->mask_width);
                fresh->backend = std::shared_ptr<oi::IInferenceBackend>(std::move(backend));
                loaded = std::move(fresh);
            }

            // 预分配本实例独立的输入张量、预处理缓冲、输出张量与后处理工作缓冲，避免 run()
            // 反复分配。
            input_tensors_.resize(1);
            st = preprocessor_.init(loaded->meta, loaded->input_name, &input_tensors_[0]);
            if (!st.ok()) return st;

            const DetsLabelsBinding& binding = loaded->binding;
            output_tensors_.clear();
            output_tensors_.resize(3);
            output_tensors_[binding.dets_index].name = "dets";
            output_tensors_[binding.dets_index].shape.reserve(3);
            output_tensors_[binding.dets_index].data.reserve(binding.num_queries * 4);
            output_tensors_[binding.labels_index].name = "labels";
            output_tensors_[binding.labels_index].shape.reserve(3);
            output_tensors_[binding.labels_index].data.reserve(binding.num_queries *
                                                               binding.num_classes);
            output_tensors_[loaded->masks_index].name = "masks";
            output_tensors_[loaded->masks_index].shape.reserve(4);
            output_tensors_[loaded->masks_index].data.reserve(binding.num_queries *
                                                              loaded->mask_plane_size);

            candidates_.clear();
            candidates_.reserve(
                std::min<std::size_t>(binding.num_queries * binding.num_classes, 65536));
            selected_.clear();
            selected_.reserve(binding.num_queries);
            query_to_det_idx_.assign(binding.num_queries, -1);

            score_threshold_ = common.score_threshold;
            contour_tolerance_px_ = contour_tolerance_px;
            effective_max_detections_ =
                common.max_detections > 0
                    ? static_cast<std::size_t>(common.max_detections)
                    : static_cast<std::size_t>(std::max(0, loaded->meta.max_detections));
            model_ = std::move(loaded);
            initialized_ = true;
            return oi::Status::Ok();
        } catch (const std::exception& e) {
            return {oi::StatusCode::kInternal, e.what()};
        } catch (...) {
            return {oi::StatusCode::kInternal, "unknown exception in segment.rf_detr::init"};
        }
    }

    oi::Status run(oi::Context& ctx, const std::vector<std::string>& input_keys,
                   const std::vector<std::string>& output_keys) override {
        try {
            if (!initialized_ || !model_ || !model_->backend) {
                return {oi::StatusCode::kFailedPrecondition, "segment.rf_detr is not initialized"};
            }
            if (input_keys.size() != 1 || output_keys.size() != 2) {
                return {oi::StatusCode::kInvalidArgument,
                        "segment.rf_detr expects 1 input key and 2 output keys"};
            }
            const oi::Image* image = ctx.get<oi::Image>(input_keys[0]);
            if (image == nullptr || image->empty()) {
                return {oi::StatusCode::kInvalidArgument, "input image is missing or empty"};
            }

            const oi::Status pre_st = preprocessor_.preprocess(*image, &input_tensors_[0]);
            if (!pre_st.ok()) return pre_st;

            const oi::Status infer_st = model_->backend->infer(input_tensors_, &output_tensors_);
            if (!infer_st.ok()) return infer_st;

            if (output_tensors_.size() != 3) {
                return {oi::StatusCode::kInternal, "inference backend returned unexpected outputs"};
            }
            const DetsLabelsBinding& binding = model_->binding;
            const oi::Tensor& dets_tensor = output_tensors_[binding.dets_index];
            const oi::Tensor& labels_tensor = output_tensors_[binding.labels_index];
            const oi::Tensor& masks_tensor = output_tensors_[model_->masks_index];
            if (dets_tensor.data.size() != binding.num_queries * 4 ||
                labels_tensor.data.size() != binding.num_queries * binding.num_classes ||
                masks_tensor.data.size() != binding.num_queries * model_->mask_plane_size) {
                return {oi::StatusCode::kInternal,
                        "inference backend returned output tensor with unexpected element count"};
            }

            selectQueries(labels_tensor.data, binding.num_queries, binding.num_classes,
                          model_->meta.classes, score_threshold_, effective_max_detections_,
                          &candidates_, &selected_);

            std::vector<oi::Detection> detections;
            detections.reserve(selected_.size());
            std::fill(query_to_det_idx_.begin(), query_to_det_idx_.end(), -1);

            for (const SelectedQuery& item : selected_) {
                oi::Detection det;
                det.class_id = item.class_id;
                det.class_name = model_->meta.classes[static_cast<std::size_t>(item.class_id)];
                det.confidence = item.score;
                det.box = decodeBox(dets_tensor.data.data(), item.query_index, image->width,
                                    image->height);

                const int cached = query_to_det_idx_[item.query_index];
                if (cached >= 0) {
                    // 同一个查询留下多个类别时，掩膜和轮廓只算一次（mask.data 为只读共享指针）。
                    const oi::Detection& first = detections[static_cast<std::size_t>(cached)];
                    det.mask = first.mask;
                    det.mask_x = first.mask_x;
                    det.mask_y = first.mask_y;
                    det.contours = first.contours;
                } else {
                    const float* logits =
                        masks_tensor.data.data() + item.query_index * model_->mask_plane_size;
                    decodeMaskAndContours(logits, image->width, image->height, &det.mask,
                                          &det.mask_x, &det.mask_y, &det.contours);
                    query_to_det_idx_[item.query_index] = static_cast<int>(detections.size());
                }
                detections.push_back(std::move(det));
            }

            ctx.set(output_keys[1], static_cast<std::int64_t>(detections.size()));
            ctx.set(output_keys[0], std::move(detections));
            return oi::Status::Ok();
        } catch (const std::exception& e) {
            return {oi::StatusCode::kInternal, e.what()};
        } catch (...) {
            return {oi::StatusCode::kInternal, "unknown exception in segment.rf_detr::run"};
        }
    }

private:
    // 在局部包围盒内按 INTER_LINEAR 坐标做先横后竖两遍双线性插值并提取轮廓。
    void decodeMaskAndContours(const float* logits, int img_w, int img_h, oi::Image* out_mask,
                               int* out_mask_x, int* out_mask_y,
                               std::vector<std::vector<oi::Point2D>>* out_contours) {
        *out_mask = oi::Image{};
        *out_mask_x = 0;
        *out_mask_y = 0;
        out_contours->clear();

        // 1. 找出大于 0 的掩膜格子的外接范围；全部 <= 0 时双线性插值不可能出现正值。
        const int mask_width = model_->mask_width;
        const int mask_height = model_->mask_height;
        int pos_x_min = mask_width;
        int pos_x_max = -1;
        int pos_y_min = mask_height;
        int pos_y_max = -1;
        for (int gy = 0; gy < mask_height; ++gy) {
            const float* row =
                logits + static_cast<std::size_t>(gy) * static_cast<std::size_t>(mask_width);
            for (int gx = 0; gx < mask_width; ++gx) {
                if (row[gx] > 0.0f) {
                    if (gy < pos_y_min) pos_y_min = gy;
                    pos_y_max = gy;
                    if (gx < pos_x_min) pos_x_min = gx;
                    if (gx > pos_x_max) pos_x_max = gx;
                }
            }
        }
        if (pos_y_max < pos_y_min) return;

        // 2. 四周各扩 1 格并按 INTER_LINEAR 逆映射到原图像素范围（再留 1 像素防浮点边界舍入）。
        // 原图像素 x 对应的格子坐标 sx = (x + 0.5) * Mw / W - 0.5：
        // 只有 pos_x_min - 1 < sx < pos_x_max + 1（或贴边钳位到 0 / Mw-1）时才会用到正值格子。
        const double inv_scale_x = static_cast<double>(img_w) / static_cast<double>(mask_width);
        const double inv_scale_y = static_cast<double>(img_h) / static_cast<double>(mask_height);
        const int x_lo =
            pos_x_min == 0
                ? 0
                : std::clamp(static_cast<int>(std::floor(
                                 (static_cast<double>(pos_x_min) - 0.5) * inv_scale_x - 0.5)) -
                                 1,
                             0, img_w - 1);
        const int x_hi =
            pos_x_max == mask_width - 1
                ? img_w - 1
                : std::clamp(static_cast<int>(std::ceil(
                                 (static_cast<double>(pos_x_max) + 1.5) * inv_scale_x - 0.5)) +
                                 1,
                             0, img_w - 1);
        const int y_lo =
            pos_y_min == 0
                ? 0
                : std::clamp(static_cast<int>(std::floor(
                                 (static_cast<double>(pos_y_min) - 0.5) * inv_scale_y - 0.5)) -
                                 1,
                             0, img_h - 1);
        const int y_hi =
            pos_y_max == mask_height - 1
                ? img_h - 1
                : std::clamp(static_cast<int>(std::ceil(
                                 (static_cast<double>(pos_y_max) + 1.5) * inv_scale_y - 0.5)) +
                                 1,
                             0, img_h - 1);

        const int roi_w = x_hi - x_lo + 1;
        const int roi_h = y_hi - y_lo + 1;

        // 3. 预计算局部 ROI 的横纵下标与权重（每列、每行只算一次）。
        fillLinearTable(x_lo, roi_w, img_w, mask_width, &x_idx0_, &x_idx1_, &x_w1_);
        fillLinearTable(y_lo, roi_h, img_h, mask_height, &y_idx0_, &y_idx1_, &y_w1_);

        // 4. 先横向插值：只算竖向插值会访问到的格子行 [gy_lo, gy_hi]。
        const int gy_lo = y_idx0_.front();
        const int gy_hi = y_idx1_.back();
        const int gy_count = gy_hi - gy_lo + 1;
        horiz_buf_.resize(static_cast<std::size_t>(gy_count) * static_cast<std::size_t>(roi_w));
        for (int gy = gy_lo; gy <= gy_hi; ++gy) {
            const float* src =
                logits + static_cast<std::size_t>(gy) * static_cast<std::size_t>(mask_width);
            float* dst = horiz_buf_.data() +
                         static_cast<std::size_t>(gy - gy_lo) * static_cast<std::size_t>(roi_w);
            for (int u = 0; u < roi_w; ++u) {
                const float w1 = x_w1_[static_cast<std::size_t>(u)];
                dst[u] = (1.0f - w1) * src[x_idx0_[static_cast<std::size_t>(u)]] +
                         w1 * src[x_idx1_[static_cast<std::size_t>(u)]];
            }
        }

        // 5. 再竖向插值、按 > 0 二值化，并统计目标像素的紧外接矩形。
        bin_buf_.resize(static_cast<std::size_t>(roi_h) * static_cast<std::size_t>(roi_w));
        int tight_x_min = roi_w;
        int tight_x_max = -1;
        int tight_y_min = roi_h;
        int tight_y_max = -1;
        for (int v = 0; v < roi_h; ++v) {
            const float* h0 =
                horiz_buf_.data() +
                static_cast<std::size_t>(y_idx0_[static_cast<std::size_t>(v)] - gy_lo) *
                    static_cast<std::size_t>(roi_w);
            const float* h1 =
                horiz_buf_.data() +
                static_cast<std::size_t>(y_idx1_[static_cast<std::size_t>(v)] - gy_lo) *
                    static_cast<std::size_t>(roi_w);
            const float w1 = y_w1_[static_cast<std::size_t>(v)];
            const float w0 = 1.0f - w1;
            std::uint8_t* dst =
                bin_buf_.data() + static_cast<std::size_t>(v) * static_cast<std::size_t>(roi_w);
            for (int u = 0; u < roi_w; ++u) {
                dst[u] = (w0 * h0[u] + w1 * h1[u]) > 0.0f ? std::uint8_t{255} : std::uint8_t{0};
            }
            int row_first = 0;
            while (row_first < roi_w && dst[row_first] == 0) ++row_first;
            if (row_first < roi_w) {
                int row_last = roi_w - 1;
                while (row_last > row_first && dst[row_last] == 0) --row_last;
                if (v < tight_y_min) tight_y_min = v;
                tight_y_max = v;
                if (row_first < tight_x_min) tight_x_min = row_first;
                if (row_last > tight_x_max) tight_x_max = row_last;
            }
        }
        if (tight_y_max < tight_y_min) return;

        // 6. 新分配收紧后的掩膜（不修改上一帧输出），同时拷贝一份到复用工作区供 findContours。
        const int tight_w = tight_x_max - tight_x_min + 1;
        const int tight_h = tight_y_max - tight_y_min + 1;
        oi::Image mask = oi::Image::allocate(tight_w, tight_h, 1, oi::PixelDepth::kU8);
        contour_work_buf_.create(tight_h, tight_w, CV_8UC1);
        for (int r = 0; r < tight_h; ++r) {
            const std::uint8_t* src =
                bin_buf_.data() +
                static_cast<std::size_t>(tight_y_min + r) * static_cast<std::size_t>(roi_w) +
                static_cast<std::size_t>(tight_x_min);
            std::memcpy(mask.data.get() + static_cast<std::size_t>(r) * mask.stride, src,
                        static_cast<std::size_t>(tight_w));
            std::memcpy(contour_work_buf_.ptr<std::uint8_t>(r), src,
                        static_cast<std::size_t>(tight_w));
        }

        const int mask_x = x_lo + tight_x_min;
        const int mask_y = y_lo + tight_y_min;
        *out_mask = std::move(mask);
        *out_mask_x = mask_x;
        *out_mask_y = mask_y;

        // 7. 提取轮廓（含外轮廓和孔，RETR_CCOMP），按容差简化并限制每条不超过 512 个点。
        raw_contours_.clear();
        cv::findContours(contour_work_buf_, raw_contours_, cv::RETR_CCOMP, cv::CHAIN_APPROX_NONE);

        const double max_tol_bound = static_cast<double>(std::max(tight_w, tight_h)) * 2.0 + 1.0;
        out_contours->reserve(raw_contours_.size());
        for (const auto& raw : raw_contours_) {
            if (raw.size() < 3) continue;

            poly_buf_.clear();
            bool collapsed_by_initial_tol = false;
            if (contour_tolerance_px_ > 0.0) {
                cv::approxPolyDP(raw, poly_buf_, contour_tolerance_px_, /*closed=*/true);
                if (poly_buf_.size() < 3) {
                    poly_buf_ = raw;
                    collapsed_by_initial_tol = true;
                }
            } else {
                poly_buf_ = raw;
            }

            if (poly_buf_.size() > kMaxContourPoints) {
                auto bisectRange = [&](double lo, double hi) {
                    bool rescued = false;
                    for (int iter = 0; iter < 16; ++iter) {
                        const double mid = 0.5 * (lo + hi);
                        capped_buf_.clear();
                        cv::approxPolyDP(raw, capped_buf_, mid, /*closed=*/true);
                        if (capped_buf_.size() >= 3 && capped_buf_.size() <= kMaxContourPoints) {
                            poly_buf_.swap(capped_buf_);
                            rescued = true;
                            break;
                        }
                        if (capped_buf_.size() > kMaxContourPoints) {
                            lo = mid;
                        } else {
                            hi = mid;
                        }
                    }
                    if (!rescued) {
                        poly_buf_.clear();
                    }
                };

                if (collapsed_by_initial_tol) {
                    // 初始容差已经退化到 <3 点但原始轮廓超过 512 点，在 (0, contour_tolerance_px_)
                    // 二分。
                    bisectRange(0.0, contour_tolerance_px_);
                } else {
                    double prev_tol = contour_tolerance_px_;
                    double tol = contour_tolerance_px_ > 0.0 ? contour_tolerance_px_ * 2.0 : 1.0;
                    while (poly_buf_.size() > kMaxContourPoints && tol <= max_tol_bound) {
                        capped_buf_.clear();
                        cv::approxPolyDP(raw, capped_buf_, tol, /*closed=*/true);
                        if (capped_buf_.size() >= 3 && capped_buf_.size() <= kMaxContourPoints) {
                            poly_buf_.swap(capped_buf_);
                            break;
                        }
                        if (capped_buf_.size() > kMaxContourPoints) {
                            poly_buf_.swap(capped_buf_);
                            prev_tol = tol;
                            tol *= 2.0;
                            continue;
                        }
                        // 容差加倍一步跨过 512 直接退化到 <3 点时，在 (prev_tol, tol) 内二分。
                        bisectRange(prev_tol, tol);
                        break;
                    }
                }
            }

            if (poly_buf_.size() < 3 || poly_buf_.size() > kMaxContourPoints) continue;

            std::vector<oi::Point2D> pts;
            pts.reserve(poly_buf_.size());
            for (const cv::Point& p : poly_buf_) {
                pts.push_back(
                    {static_cast<double>(mask_x + p.x), static_cast<double>(mask_y + p.y)});
            }
            out_contours->push_back(std::move(pts));
        }
    }

    // 加载完成后只读，可被改参数的新实例安全共享。
    struct LoadedModel {
        ModelLoadKey key;
        oi::ModelMeta meta;
        std::vector<oi::TensorDesc> inputs;
        std::vector<oi::TensorDesc> outputs;
        std::string input_name;
        DetsLabelsBinding binding;
        std::size_t masks_index = 2;
        int mask_height = 0;
        int mask_width = 0;
        std::size_t mask_plane_size = 0;
        std::shared_ptr<oi::IInferenceBackend> backend;
    };

    const oi::Registry* host_registry_ = nullptr;
    const oi::IOperator* host_previous_ = nullptr;
    bool initialized_ = false;
    std::shared_ptr<const LoadedModel> model_;
    double score_threshold_ = 0.5;
    double contour_tolerance_px_ = 2.0;
    std::size_t effective_max_detections_ = 0;

    // 预分配与热路径复用的中间缓冲区，每个实例各自一份。
    oi::ModelInputPreprocessor preprocessor_;
    std::vector<oi::Tensor> input_tensors_;
    std::vector<oi::Tensor> output_tensors_;
    std::vector<Candidate> candidates_;
    std::vector<SelectedQuery> selected_;
    std::vector<int> query_to_det_idx_;

    std::vector<int> x_idx0_;
    std::vector<int> x_idx1_;
    std::vector<float> x_w1_;
    std::vector<int> y_idx0_;
    std::vector<int> y_idx1_;
    std::vector<float> y_w1_;
    std::vector<float> horiz_buf_;
    std::vector<std::uint8_t> bin_buf_;
    cv::Mat contour_work_buf_;
    std::vector<std::vector<cv::Point>> raw_contours_;
    std::vector<cv::Point> poly_buf_;
    std::vector<cv::Point> capped_buf_;
};

}  // namespace

std::unique_ptr<oi::IOperator> createSegmentRfDetr() { return std::make_unique<SegmentRfDetrOp>(); }

}  // namespace oi_rf_detr
