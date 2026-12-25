// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "text_recognizer.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <opencv2/imgproc.hpp>
#include <unordered_map>
#include <utility>

#include "oi/charset.h"

namespace oi_read_ocr {
namespace {

// 官方训练和推理时，不到 320 宽的补到 320。
constexpr int kMinWidth = 320;
// 宽度取它的倍数，常见的宽度就那么几种，后端不用每次重新准备。
constexpr int kWidthStep = 32;
// 后端只支持固定尺寸时编译这几种宽度，更长的行压到最后一种。
constexpr int kFixedWidths[] = {320, 640, 1280};
// 限定了字以后，得分在能出现的字里重新分。它们加起来还不到这么多时，说明图上不是这些字，按它算，得分就低。
constexpr double kMinAllowedMass = 0.1;

}  // namespace

oi::Status TextRecognizer::loadModel(const BackendChoice& choice, const std::string& onnx_path,
                                     std::shared_ptr<const LoadedTextRecognizer>* out) {
    oi::ModelMeta meta;
    oi::Status st = loadOcrMeta(onnx_path, "text_recognize", &meta);
    if (!st.ok()) return st;

    auto loaded = std::make_shared<LoadedTextRecognizer>();
    loaded->height = meta.input_height;
    loaded->max_width = meta.input_width;
    loaded->classes = std::move(meta.classes);

    for (const int width : kFixedWidths) {
        if (width > loaded->max_width) break;
        LoadedTextRecognizer::Session session;
        std::unique_ptr<oi::IInferenceBackend> backend;
        bool fixed = false;
        st = loadOcrBackend(choice, onnx_path, {1, 3, loaded->height, width}, &backend, &fixed);
        if (!st.ok()) return st;
        const std::vector<std::int64_t> output = backend->outputs()[0].shape;
        const auto slots = static_cast<std::int64_t>(loaded->classes.size());
        if (output.size() != 3 || (output[2] != -1 && output[2] != slots)) {
            return {oi::StatusCode::kInvalidArgument,
                    onnx_path + ": model.json lists " + std::to_string(slots) +
                        " classes, but the model output has a different size"};
        }
        if (loaded->sessions.empty()) {
            loaded->input_name = backend->inputs()[0].name;
        }
        session.backend = std::shared_ptr<oi::IInferenceBackend>(std::move(backend));
        if (fixed) session.width = width;
        loaded->sessions.push_back(std::move(session));
        if (!fixed) break;
    }
    if (loaded->sessions.empty()) {
        return {oi::StatusCode::kInvalidArgument,
                onnx_path + ": input_width must be at least " + std::to_string(kMinWidth)};
    }
    loaded->normalizer.init(meta);
    *out = std::move(loaded);
    return oi::Status::Ok();
}

oi::Status TextRecognizer::init(std::shared_ptr<const LoadedTextRecognizer> model,
                                const std::string& charset) {
    reset();
    if (!model || model->sessions.empty()) {
        return {oi::StatusCode::kFailedPrecondition, "text recognizer model is empty"};
    }
    model_ = std::move(model);
    const oi::Status st = setCharset(charset);
    if (!st.ok()) {
        reset();
        return st;
    }
    inputs_.resize(1);
    inputs_[0].name = model_->input_name;
    return oi::Status::Ok();
}

void TextRecognizer::reset() {
    model_.reset();
    space_ = 0;
    allowed_.clear();
    is_allowed_.clear();
    allow_space_ = true;
    inputs_.clear();
    outputs_.clear();
}

oi::Status TextRecognizer::setCharset(const std::string& charset) {
    const auto& classes = model_->classes;
    std::unordered_map<std::string, std::size_t> slots;
    for (std::size_t i = 1; i < classes.size(); ++i) {
        if (!classes[i].empty()) slots.emplace(classes[i], i);
    }
    const auto space = slots.find(" ");
    space_ = space == slots.end() ? 0 : space->second;
    allowed_.clear();
    is_allowed_.assign(classes.size(), charset.empty() ? 1 : 0);
    allow_space_ = charset.empty();
    if (charset.empty()) return oi::Status::Ok();

    std::vector<oi::CharRange> ranges;
    const oi::Status st = oi::parseCharset(charset, &ranges);
    if (!st.ok()) return st;
    const auto allow = [this](std::size_t slot) {
        if (slot == space_) {
            allow_space_ = true;
        } else if (is_allowed_[slot] == 0) {
            is_allowed_[slot] = 1;
            allowed_.push_back(slot);
        }
    };
    for (const oi::CharRange& range : ranges) {
        if (range.first != range.last) {
            for (const auto& [name, slot] : slots) {
                if (range.contains(name)) allow(slot);
            }
            continue;
        }
        const auto it = slots.find(range.first);
        if (it == slots.end()) {
            return {oi::StatusCode::kInvalidArgument,
                    "parameter 'charset': the model cannot read \"" + range.first + "\""};
        }
        allow(it->second);
    }
    if (allowed_.empty()) {
        return {oi::StatusCode::kInvalidArgument,
                "parameter 'charset' must contain a character other than the space"};
    }
    std::sort(allowed_.begin(), allowed_.end());
    return oi::Status::Ok();
}

std::size_t TextRecognizer::pick(const float* scores, double* score) const {
    const auto& classes = model_->classes;
    const std::size_t best =
        static_cast<std::size_t>(std::max_element(scores, scores + classes.size()) - scores);
    *score = scores[best];
    if (best == 0 || allowed_.empty()) return best;
    if (best == space_) return allow_space_ ? best : 0;
    // 这里有一个字。不在限定里的，换成限定里最像的那个，不能悄悄丢掉。
    std::size_t chosen = allowed_[0];
    double mass = 0.0;
    for (const std::size_t slot : allowed_) {
        mass += scores[slot];
        if (scores[slot] > scores[chosen]) chosen = slot;
    }
    *score = std::min(1.0, scores[chosen] / std::max(mass, kMinAllowedMass));
    return chosen;
}

oi::Status TextRecognizer::read(const cv::Mat& line, ReadResult* result) {
    *result = ReadResult{};
    if (!model_ || model_->sessions.empty()) {
        return {oi::StatusCode::kFailedPrecondition, "text recognizer is not initialized"};
    }
    const int height = model_->height;
    const int max_width = model_->max_width;
    // 高缩到 48，宽按比例。
    const double ratio = static_cast<double>(line.cols) / line.rows;
    int width = std::clamp(static_cast<int>(std::ceil(height * ratio)), 1, max_width);
    const LoadedTextRecognizer::Session* session = &model_->sessions[0];
    int input_width = std::max(kMinWidth, (width + kWidthStep - 1) / kWidthStep * kWidthStep);
    if (session->width > 0) {
        for (const LoadedTextRecognizer::Session& s : model_->sessions) {
            session = &s;
            if (width <= s.width) break;
        }
        input_width = session->width;
        width = std::min(width, input_width);
    }
    input_width = std::min(input_width, max_width);
    cv::resize(line, resized_, cv::Size(width, height), 0.0, 0.0, cv::INTER_LINEAR);
    model_->normalizer.write(resized_, height, input_width, &inputs_[0]);
    const oi::Status st = session->backend->infer(inputs_, &outputs_);
    if (!st.ok()) return st;

    const auto& classes = model_->classes;
    const std::size_t slots = classes.size();
    if (outputs_.size() != 1 || outputs_[0].data.empty() || outputs_[0].data.size() % slots != 0) {
        return {oi::StatusCode::kInternal,
                "the text recognition model returned an unexpected output"};
    }
    // CTC：连着重复的只算一个字，空白隔开的算两个。
    const std::size_t steps = outputs_[0].data.size() / slots;
    std::size_t previous = 0;
    double sum = 0.0;
    std::size_t count = 0;
    double min_score = 1.0;
    for (std::size_t t = 0; t < steps; ++t) {
        double score = 0.0;
        const std::size_t slot = pick(outputs_[0].data.data() + t * slots, &score);
        if (slot != 0 && slot != previous) {
            result->text += classes[slot];
            if (slot != space_) {
                min_score = std::min(min_score, score);
                sum += score;
                ++count;
            }
        }
        previous = slot;
    }
    const std::size_t first = result->text.find_first_not_of(' ');
    if (count == 0 || first == std::string::npos) {
        result->text.clear();
        return oi::Status::Ok();
    }
    result->text = result->text.substr(first, result->text.find_last_not_of(' ') - first + 1);
    result->min_score = min_score;
    result->mean_score = sum / static_cast<double>(count);
    return oi::Status::Ok();
}

}  // namespace oi_read_ocr
