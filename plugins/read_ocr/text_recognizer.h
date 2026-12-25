// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 读一行文字：PP-OCR 的 CTC 模型。
#pragma once

#include <cstddef>
#include <memory>
#include <opencv2/core.hpp>
#include <string>
#include <vector>

#include "ocr_model.h"

namespace oi_read_ocr {

struct ReadResult {
    std::string text;         // UTF-8，首尾不带空格
    double min_score = 0.0;   // 最没把握的那个字，空格不算；没读出字时是 0
    double mean_score = 0.0;  // 各个字的平均
};

// 加载完成后只读，三个宽度的后端与类别表一起给改参数的新实例安全共享。
struct LoadedTextRecognizer {
    struct Session {
        std::shared_ptr<oi::IInferenceBackend> backend;
        int width = 0;  // 只支持这个宽；0 表示都行
    };

    std::vector<std::string> classes;
    int height = 48;
    int max_width = 3200;
    std::string input_name;
    BgrNormalizer normalizer;
    std::vector<Session> sessions;
};

class TextRecognizer {
public:
    static oi::Status loadModel(const BackendChoice& choice, const std::string& onnx_path,
                                std::shared_ptr<const LoadedTextRecognizer>* out);

    // 绑定已加载的只读模型并按 charset 建本实例自己的限定字符表和工作缓冲。
    // charset 是能出现的字，例如 "0-9A-Z/-"；空表示都认。
    oi::Status init(std::shared_ptr<const LoadedTextRecognizer> model, const std::string& charset);
    void reset();

    // line 是 8 位 BGR，已经转正。
    oi::Status read(const cv::Mat& line, ReadResult* result);

private:
    oi::Status setCharset(const std::string& charset);
    // 一个时间步选哪个槽位，0 是空白。
    std::size_t pick(const float* scores, double* score) const;

    std::shared_ptr<const LoadedTextRecognizer> model_;
    std::size_t space_ = 0;             // 空格的槽位，没有时是 0
    std::vector<std::size_t> allowed_;  // 限定的字，不含空格；空表示不限
    std::vector<char> is_allowed_;
    bool allow_space_ = true;

    cv::Mat resized_;
    std::vector<oi::Tensor> inputs_;
    std::vector<oi::Tensor> outputs_;
};

}  // namespace oi_read_ocr
