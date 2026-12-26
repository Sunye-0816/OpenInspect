// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// RF-DETR 检测与分割算子（detect.rf_detr / segment.rf_detr）的插件内部共用实现：
// 参数定义与解析、model.json 读取与许可证检查、推理后端创建与模型加载、
// input/dets/labels 张量形状核对、选查询（保留查询号 q）与检测框坐标换算。
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "oi/inference.h"
#include "oi/model_meta.h"
#include "oi/operator.h"
#include "oi/registry.h"
#include "oi/status.h"
#include "oi/types.h"

namespace oi_rf_detr {

// OpenCV 在 macOS 和 Linux 上静态链接并携带 zlib，与 measure.caliper 保持一致。
inline constexpr char kPluginLicense[] = "Apache-2.0 AND Zlib";
inline constexpr std::int64_t kMaxDetectionsCap = 1000000;

// RF-DETR 系列算子共用的 6 个参数。
struct CommonParams {
    std::string model_path;
    std::string backend_name;
    std::string device;
    std::string precision;
    double score_threshold = 0.5;
    std::int64_t max_detections = 0;
};

// 决定是否需要重新加载模型的参数集合（与标上 needs_stop 的参数一致）。
struct ModelLoadKey {
    std::string model_path;
    std::string backend_name;
    std::string device;
    std::string precision;

    bool operator==(const ModelLoadKey& other) const {
        return model_path == other.model_path && backend_name == other.backend_name &&
               device == other.device && precision == other.precision;
    }
};

// 后端输出张量中 dets / labels 的下标与维度信息。
struct DetsLabelsBinding {
    std::size_t dets_index = 0;
    std::size_t labels_index = 1;
    std::size_t num_queries = 0;
    std::size_t num_classes = 0;
};

// 选查询时的内部候选缓冲项（由调用方持有并跨帧复用，避免 run() 反复分配）。
struct Candidate {
    float score = 0.0f;
    std::size_t flat_idx = 0;  // q * C + c
};

// 选查询并去掉空类别槽位后的单条结果；保留 query_index 供分割算子取第 q 张掩膜。
struct SelectedQuery {
    std::size_t query_index = 0;
    int class_id = 0;
    float score = 0.0f;
};

// 将参数标为“高级”（界面的参数面板里默认收起）。
oi::ParamDef makeAdvancedParam(oi::ParamDef def);

// 将参数标为“运行中不可修改”（改动后会重新加载模型，须先停止运行）。
oi::ParamDef makeNeedsStopParam(oi::ParamDef def);

// 返回 detect.rf_detr 与 segment.rf_detr 共用的 6 个参数定义。
std::vector<oi::ParamDef> commonParams();

// 把张量形状格式化为 "[d0, d1, ...]" 供错误信息使用。
std::string formatShape(const std::vector<std::int64_t>& shape);

// 通用参数读取辅助函数（供共用参数及子类专属参数复用）。
oi::Status readStringParam(const oi::Params& params, const std::string& name, bool required,
                           const std::string& default_val, std::string* out);
oi::Status readDoubleParam(const oi::Params& params, const std::string& name, double default_val,
                           double lo, double hi, double* out);
oi::Status readIntParam(const oi::Params& params, const std::string& name, std::int64_t default_val,
                        std::int64_t lo, std::int64_t hi, std::int64_t* out);

// 解析 RF-DETR 算子的 6 个共用参数。
oi::Status parseCommonParams(const oi::Params& params, CommonParams* out);

// 从 model_path 同目录读取 model.json，核对 task、允许的 architecture 前缀（后缀非空）、resize 与
// 权重许可证。
oi::Status loadAndCheckModelMeta(const std::string& model_path, const std::string& expected_task,
                                 const std::vector<std::string>& allowed_arch_prefixes,
                                 oi::ModelMeta* out_meta, std::string* out_meta_path);

// 通过宿主注册表创建推理后端并调用 backend->load() 加载模型。
oi::Status createAndLoadBackend(const oi::Registry* registry, const char* op_name,
                                const CommonParams& params, const std::string& meta_path,
                                std::unique_ptr<oi::IInferenceBackend>* out_backend);

// 核对模型唯一输入张量形状为 [1 或 -1, C_in, H, W]，并输出其张量名。
oi::Status validateInputTensor(const std::vector<oi::TensorDesc>& inputs, const oi::ModelMeta& meta,
                               std::string* out_input_name);

// 核对后端输出总数与其中的 dets [1, Q, 4]、labels [1, Q, C] 形状（不依赖输出顺序）。
oi::Status validateDetsLabelsOutputs(const std::vector<oi::TensorDesc>& outputs,
                                     std::size_t expected_classes,
                                     std::size_t expected_output_count, DetsLabelsBinding* out);

// 按 rfdetr PostProcess 规则选查询：
//   1. sigmoid 得分严格大于 score_threshold；
//   2. 按 (得分降序, 展平下标 q * C + c 升序) 取前 max_detections 个（0 表示不限制）；
//   3. 丢弃 classes[c] 为空的槽位（空槽位在取前 K 时照常占位）。
// 返回结果按同样顺序写入 out，每项带有查询号 query_index。
void selectQueries(const std::vector<float>& labels_data, std::size_t num_queries,
                   std::size_t num_classes, const std::vector<std::string>& classes,
                   double score_threshold, std::size_t max_detections,
                   std::vector<Candidate>* scratch_candidates, std::vector<SelectedQuery>* out);

// 把第 query_index 个查询的归一化框 (cx, cy, w, h) 换算为 OpenInspect 像素中心坐标的 kRect：
// 缩放到原图 [0, image_width] x [0, image_height] 并裁剪，再按像素中心原点减 0.5。
oi::Region decodeBox(const float* dets_data, std::size_t query_index, int image_width,
                     int image_height);

// 算子工厂（供 plugin.cpp 注册）。
std::unique_ptr<oi::IOperator> createDetectRfDetr();
std::unique_ptr<oi::IOperator> createSegmentRfDetr();

}  // namespace oi_rf_detr
