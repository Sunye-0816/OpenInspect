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

// 加载完成后只读，可被改参数的新实例安全共享。
struct LoadedTextDetector {
    int max_side = 1280;  // 已按模型输入尺寸和步长对齐
    bool fixed = false;   // 后端只支持 max_side × max_side
    std::string input_name;
    BgrNormalizer normalizer;
    std::shared_ptr<oi::IInferenceBackend> backend;
};

class TextDetector {
public:
    static oi::Status loadModel(const BackendChoice& choice, const std::string& onnx_path,
                                int max_side, std::shared_ptr<const LoadedTextDetector>* out);

    // 绑定已加载的只读模型并初始化本实例自己的阈值与工作缓冲。
    void init(std::shared_ptr<const LoadedTextDetector> model, double box_threshold);
    void reset();

    // image 是 8 位 BGR。结果是 image 的坐标，方向偏离水平不超过 45°；高是宽 1.5 倍以上的
    // 当成转了 90° 的字，方向朝下。按把握从高到低排，最多 kMaxLines 行。
    oi::Status detect(const cv::Mat& image, std::vector<TextLine>* lines);

    static constexpr std::size_t kMaxLines = 200;

private:
    oi::Status findLines(const cv::Mat& prob, double scale_x, double scale_y,
                         std::vector<TextLine>* lines);

    double box_threshold_ = 0.45;
    std::shared_ptr<const LoadedTextDetector> model_;
    cv::Mat resized_;
    cv::Mat binary_;
    cv::Mat box_mask_;
    std::vector<oi::Tensor> inputs_;
    std::vector<oi::Tensor> outputs_;
};

}  // namespace oi_read_ocr
