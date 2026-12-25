// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "text_detector.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <opencv2/imgproc.hpp>

namespace oi_read_ocr {
namespace {

// PaddleOCR 给 PP-OCRv6 的参数（inference.yml 的 PostProcess）。
constexpr double kPixelThreshold = 0.2;
constexpr double kUnclipRatio = 1.4;
constexpr std::size_t kMaxCandidates = 3000;
constexpr double kMinBoxSide = 3.0;
// 模型一共缩小 32 倍，边长要是它的倍数。
constexpr int kStride = 32;
// 比这还窄的图先放大，不然字太小。官方也是 64。
constexpr double kMinImageSide = 64.0;
// 高是宽的这么多倍时当成转了 90° 的字，和官方一样。
constexpr double kVerticalRatio = 1.5;

int roundToStride(double side, int limit) {
    const int steps = std::max(1, static_cast<int>(std::lround(side / kStride)));
    return std::min(steps * kStride, limit);
}

double length(const cv::Point2d& p) { return std::hypot(p.x, p.y); }

}  // namespace

oi::Status TextDetector::loadModel(const BackendChoice& choice, const std::string& onnx_path,
                                   int max_side, std::shared_ptr<const LoadedTextDetector>* out) {
    oi::ModelMeta meta;
    oi::Status st = loadOcrMeta(onnx_path, "text_detect", &meta);
    if (!st.ok()) return st;

    auto loaded = std::make_shared<LoadedTextDetector>();
    loaded->max_side = std::min({max_side, meta.input_width, meta.input_height});
    loaded->max_side = std::max(kStride, loaded->max_side / kStride * kStride);

    std::unique_ptr<oi::IInferenceBackend> backend;
    st = loadOcrBackend(choice, onnx_path, {1, 3, loaded->max_side, loaded->max_side}, &backend,
                        &loaded->fixed);
    if (!st.ok()) return st;
    loaded->normalizer.init(meta);
    loaded->input_name = backend->inputs()[0].name;
    loaded->backend = std::shared_ptr<oi::IInferenceBackend>(std::move(backend));
    *out = std::move(loaded);
    return oi::Status::Ok();
}

void TextDetector::init(std::shared_ptr<const LoadedTextDetector> model, double box_threshold) {
    model_ = std::move(model);
    box_threshold_ = box_threshold;
    inputs_.clear();
    outputs_.clear();
    if (model_) {
        inputs_.resize(1);
        inputs_[0].name = model_->input_name;
    }
}

void TextDetector::reset() {
    model_.reset();
    inputs_.clear();
    outputs_.clear();
}

oi::Status TextDetector::detect(const cv::Mat& image, std::vector<TextLine>* lines) {
    lines->clear();
    if (!model_ || !model_->backend) {
        return {oi::StatusCode::kFailedPrecondition, "text detector is not initialized"};
    }
    const int limit = model_->max_side;
    const double long_side = std::max(image.cols, image.rows);
    const double short_side = std::min(image.cols, image.rows);
    double scale = std::min(1.0, limit / long_side);
    if (short_side < kMinImageSide) scale = std::min(kMinImageSide / short_side, limit / long_side);
    const cv::Size size(roundToStride(image.cols * scale, limit),
                        roundToStride(image.rows * scale, limit));
    cv::resize(image, resized_, size, 0.0, 0.0, cv::INTER_LINEAR);

    // 后端只支持固定尺寸时，图放在左上角，其余补 0。
    const int height = model_->fixed ? limit : size.height;
    const int width = model_->fixed ? limit : size.width;
    model_->normalizer.write(resized_, height, width, &inputs_[0]);
    const oi::Status st = model_->backend->infer(inputs_, &outputs_);
    if (!st.ok()) return st;
    const std::size_t expected = static_cast<std::size_t>(height) * static_cast<std::size_t>(width);
    if (outputs_.size() != 1 || outputs_[0].data.size() != expected) {
        return {oi::StatusCode::kInternal,
                "the text detection model did not return a map of the input size"};
    }
    const cv::Mat full(height, width, CV_32F, outputs_[0].data.data());
    return findLines(full(cv::Rect(cv::Point(), size)),
                     static_cast<double>(image.cols) / size.width,
                     static_cast<double>(image.rows) / size.height, lines);
}

oi::Status TextDetector::findLines(const cv::Mat& prob, double scale_x, double scale_y,
                                   std::vector<TextLine>* lines) {
    cv::compare(prob, kPixelThreshold, binary_, cv::CMP_GT);
    std::vector<std::vector<cv::Point>> contours;
    cv::findContours(binary_, contours, cv::RETR_LIST, cv::CHAIN_APPROX_SIMPLE);
    if (contours.size() > kMaxCandidates) contours.resize(kMaxCandidates);

    for (const auto& contour : contours) {
        cv::RotatedRect rect = cv::minAreaRect(contour);
        if (std::min(rect.size.width, rect.size.height) < kMinBoxSide) continue;

        // 框里的平均把握。
        std::array<cv::Point2f, 4> corners;
        rect.points(corners.data());
        cv::Rect bounds = cv::boundingRect(corners) & cv::Rect(0, 0, prob.cols, prob.rows);
        if (bounds.empty()) continue;
        std::array<cv::Point, 4> polygon;
        for (std::size_t i = 0; i < corners.size(); ++i) {
            polygon[i] = cv::Point(static_cast<int>(corners[i].x) - bounds.x,
                                   static_cast<int>(corners[i].y) - bounds.y);
        }
        box_mask_.create(bounds.size(), CV_8U);
        box_mask_.setTo(0);
        cv::fillConvexPoly(box_mask_, polygon, 255);
        const double score = cv::mean(prob(bounds), box_mask_)[0];
        if (score < box_threshold_) continue;

        // 模型给的是缩小过的文字行，往外扩：距离 = 面积 × 系数 ÷ 周长。
        const double grow = static_cast<double>(rect.size.area()) * kUnclipRatio /
                            (2.0 * (rect.size.width + rect.size.height));
        rect.size.width += static_cast<float>(2.0 * grow);
        rect.size.height += static_cast<float>(2.0 * grow);

        // 换回 image 的坐标。横竖的比例差一点点，所以按四个角换，再取平均。
        rect.points(corners.data());
        std::array<cv::Point2d, 4> p;
        for (std::size_t i = 0; i < corners.size(); ++i) {
            p[i] = {(corners[i].x + 0.5) * scale_x - 0.5, (corners[i].y + 0.5) * scale_y - 0.5};
        }
        const cv::Point2d side_a = ((p[1] - p[0]) + (p[2] - p[3])) * 0.5;
        const cv::Point2d side_b = ((p[3] - p[0]) + (p[2] - p[1])) * 0.5;
        // 更接近水平的一边是从左到右的方向。
        const bool a_is_right =
            std::abs(side_a.x) * length(side_b) >= std::abs(side_b.x) * length(side_a);
        const cv::Point2d right = a_is_right ? side_a : side_b;
        TextLine line;
        line.center = (p[0] + p[1] + p[2] + p[3]) * 0.25;
        line.width = length(right);
        line.height = length(a_is_right ? side_b : side_a);
        line.right = right * ((right.x < 0.0 ? -1.0 : 1.0) / line.width);
        line.score = score;
        if (line.height >= kVerticalRatio * line.width) {
            line.right = line.down();
            std::swap(line.width, line.height);
        }
        lines->push_back(line);
    }
    std::stable_sort(lines->begin(), lines->end(),
                     [](const TextLine& a, const TextLine& b) { return a.score > b.score; });
    if (lines->size() > kMaxLines) lines->resize(kMaxLines);
    return oi::Status::Ok();
}

}  // namespace oi_read_ocr
