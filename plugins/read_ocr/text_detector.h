// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 找文字行：PP-OCR 的 DB 模型，后处理照 PaddleOCR 官方。
#pragma once

#include <memory>
#include <opencv2/core.hpp>
#include <string>
#include <vector>

#include "ocr_model.h"
#include "text_line.h"

namespace oi_read_ocr {

struct DetectorOptions {
    int max_side = 1280;          // 缩小后图片的长边最多多少像素
    double box_threshold = 0.45;  // 框里的平均把握低于它的不要
};

class TextDetector {
public:
    oi::Status load(const BackendChoice& choice, const std::string& onnx_path,
                    const DetectorOptions& options);

    // image 是 8 位 BGR。结果是 image 的坐标，方向偏离水平不超过 45°；高是宽 1.5 倍以上的
    // 当成转了 90° 的字，方向朝下。按把握从高到低排，最多 kMaxLines 行。
    oi::Status detect(const cv::Mat& image, std::vector<TextLine>* lines);

    static constexpr std::size_t kMaxLines = 200;

private:
    oi::Status findLines(const cv::Mat& prob, double scale_x, double scale_y,
                         std::vector<TextLine>* lines);

    DetectorOptions options_;
    bool fixed_ = false;  // 后端只支持 max_side × max_side
    std::unique_ptr<oi::IInferenceBackend> backend_;
    BgrNormalizer normalizer_;
    cv::Mat resized_;
    cv::Mat binary_;
    cv::Mat box_mask_;
    std::vector<oi::Tensor> inputs_;
    std::vector<oi::Tensor> outputs_;
};

}  // namespace oi_read_ocr
