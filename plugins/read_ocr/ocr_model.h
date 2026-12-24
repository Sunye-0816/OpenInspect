// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// PP-OCR 模型的查找、检查和加载，找字和读字共用。
#pragma once

#include <cstdint>
#include <memory>
#include <opencv2/core.hpp>
#include <string>
#include <vector>

#include "oi/inference.h"
#include "oi/model_meta.h"
#include "oi/registry.h"
#include "oi/status.h"

namespace oi_read_ocr {

// 用哪个推理后端。registry 只在 init() 里有效。
struct BackendChoice {
    const oi::Registry* registry = nullptr;
    std::string backend = "auto";
    std::string device = "auto";
};

// 随程序带的模型：插件旁边的 ocr_models/PP-OCRv6_<tier>_<kind>/model.onnx。kind 是 "det" 或 "rec"。
// 没装时返回 kNotFound。
oi::Status bundledModelPath(const std::string& tier, const std::string& kind, std::string* path);

// 读 model.onnx 旁边的 model.json，检查任务和许可证。
oi::Status loadOcrMeta(const std::string& onnx_path, const std::string& task, oi::ModelMeta* meta);

// 创建后端并加载模型。static_shape 是后端只支持固定尺寸时用的输入形状；加载后 *fixed 表示
// 输入是不是只能用它。检查输入是 [1, 3, H, W]。
oi::Status loadOcrBackend(const BackendChoice& choice, const std::string& onnx_path,
                          const std::vector<std::int64_t>& static_shape,
                          std::unique_ptr<oi::IInferenceBackend>* out, bool* fixed);

// 8 位 BGR 图归一化成 CHW 张量的一部分：写进 [1, 3, height, width] 的左上角，其余填 0。
class BgrNormalizer {
public:
    void init(const oi::ModelMeta& meta);
    void write(const cv::Mat& bgr, int height, int width, oi::Tensor* out) const;

private:
    float table_[3][256] = {};
};

}  // namespace oi_read_ocr
