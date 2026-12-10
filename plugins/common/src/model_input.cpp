// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "oi/model_input.h"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <opencv2/imgproc.hpp>
#include <string>

#include "oi/cv_bridge.h"

namespace oi {

Status ModelInputPreprocessor::init(const ModelMeta& meta, const std::string& input_name,
                                    Tensor* out_tensor) {
    try {
        initialized_ = false;
        element_count_ = 0;

        if (meta.resize != "stretch") {
            return {StatusCode::kInvalidArgument,
                    "model.json resize must be \"stretch\", got \"" + meta.resize + "\""};
        }
        if (meta.color != "rgb" && meta.color != "bgr" && meta.color != "gray") {
            return {StatusCode::kInvalidArgument,
                    "model.json color must be \"rgb\", \"bgr\", or \"gray\", got \"" + meta.color +
                        "\""};
        }
        const int expected_channels = (meta.color == "gray") ? 1 : 3;
        if (meta.input_channels != expected_channels) {
            return {StatusCode::kInvalidArgument,
                    "model.json color \"" + meta.color +
                        "\" requires input_channels = " + std::to_string(expected_channels) +
                        ", got " + std::to_string(meta.input_channels)};
        }
        if (meta.input_width <= 0 || meta.input_height <= 0) {
            return {StatusCode::kInvalidArgument,
                    "model.json input_width and input_height must be positive"};
        }
        const std::size_t ch = static_cast<std::size_t>(meta.input_channels);
        if (meta.mean.size() != ch || meta.stddev.size() != ch) {
            return {StatusCode::kInvalidArgument,
                    "model.json mean/std length must equal input_channels"};
        }

        std::vector<float> mean_f(ch);
        std::vector<float> std_f(ch);
        for (std::size_t c = 0; c < ch; ++c) {
            if (!std::isfinite(meta.mean[c])) {
                return {StatusCode::kInvalidArgument, "model.json mean values must be finite"};
            }
            if (!std::isfinite(meta.stddev[c]) || meta.stddev[c] <= 0.0) {
                return {StatusCode::kInvalidArgument,
                        "model.json std values must be finite and positive"};
            }
            mean_f[c] = static_cast<float>(meta.mean[c]);
            std_f[c] = static_cast<float>(meta.stddev[c]);
        }

        const std::size_t elem_count = ch * static_cast<std::size_t>(meta.input_height) *
                                       static_cast<std::size_t>(meta.input_width);

        resized_buf_.create(meta.input_height, meta.input_width,
                            CV_MAKETYPE(CV_32F, meta.input_channels));

        if (out_tensor != nullptr) {
            out_tensor->name = input_name;
            out_tensor->shape = {1, meta.input_channels, meta.input_height, meta.input_width};
            out_tensor->data.resize(elem_count);
        }

        input_width_ = meta.input_width;
        input_height_ = meta.input_height;
        input_channels_ = meta.input_channels;
        element_count_ = elem_count;
        input_name_ = input_name;
        color_ = meta.color;
        mean_ = std::move(mean_f);
        stddev_ = std::move(std_f);
        initialized_ = true;
        return Status::Ok();
    } catch (const std::exception& e) {
        return {StatusCode::kInternal, e.what()};
    } catch (...) {
        return {StatusCode::kInternal, "unknown exception in ModelInputPreprocessor::init"};
    }
}

Status ModelInputPreprocessor::preprocess(const Image& image, Tensor* out_tensor) {
    try {
        if (!initialized_) {
            return {StatusCode::kFailedPrecondition, "ModelInputPreprocessor is not initialized"};
        }
        if (out_tensor == nullptr) {
            return {StatusCode::kInvalidArgument, "output tensor pointer is null"};
        }
        if (image.empty()) {
            return {StatusCode::kInvalidArgument, "input image is missing or empty"};
        }
        if (image.channels != 1 && image.channels != 3 && image.channels != 4) {
            return {StatusCode::kInvalidArgument,
                    "unsupported image channel count: " + std::to_string(image.channels) +
                        " (expected 1, 3, or 4)"};
        }
        if (image.depth != PixelDepth::kU8 && image.depth != PixelDepth::kU16 &&
            image.depth != PixelDepth::kF32) {
            return {StatusCode::kInvalidArgument, "unsupported image pixel depth"};
        }

        if (out_tensor->name.empty() && !input_name_.empty()) {
            out_tensor->name = input_name_;
        }
        if (out_tensor->shape.size() != 4 || out_tensor->shape[0] != 1 ||
            out_tensor->shape[1] != input_channels_ || out_tensor->shape[2] != input_height_ ||
            out_tensor->shape[3] != input_width_) {
            out_tensor->shape = {1, input_channels_, input_height_, input_width_};
        }
        if (out_tensor->data.size() != element_count_) {
            out_tensor->data.resize(element_count_);
        }

        const cv::Mat src = toMat(image);

        // 第 1 步：像素值换算到 0~1 的 float32。
        cv::Mat float_view;
        if (image.depth == PixelDepth::kU8) {
            float_buf_.create(src.rows, src.cols, CV_MAKETYPE(CV_32F, src.channels()));
            src.convertTo(float_buf_, CV_32F, 1.0 / 255.0);
            float_view = float_buf_;
        } else if (image.depth == PixelDepth::kU16) {
            // U16 先整除 257 变为 8 位，再除以 255（与 rfdetr / Dinomaly 训练预处理一致）。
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
        if (color_ == "rgb") {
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
        } else if (color_ == "bgr") {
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
        if (channel_view.cols == input_width_ && channel_view.rows == input_height_) {
            resized_view = channel_view;
        } else {
            cv::resize(channel_view, resized_buf_, cv::Size(input_width_, input_height_), 0.0, 0.0,
                       cv::INTER_LINEAR);
            resized_view = resized_buf_;
        }

        // 第 4 步：按通道算 (x - mean[c]) / stddev[c]，排成 NCHW 的 float32。
        const int H = input_height_;
        const int W = input_width_;
        const std::size_t hw = static_cast<std::size_t>(H) * static_cast<std::size_t>(W);
        float* dst = out_tensor->data.data();

        if (input_channels_ == 1) {
            const float m0 = mean_[0];
            const float s0 = stddev_[0];
            for (int y = 0; y < H; ++y) {
                const float* row = resized_view.ptr<float>(y);
                float* out_row = dst + static_cast<std::size_t>(y) * static_cast<std::size_t>(W);
                for (int x = 0; x < W; ++x) out_row[x] = (row[x] - m0) / s0;
            }
        } else {
            float* dst0 = dst;
            float* dst1 = dst0 + hw;
            float* dst2 = dst1 + hw;
            const float m0 = mean_[0];
            const float m1 = mean_[1];
            const float m2 = mean_[2];
            const float s0 = stddev_[0];
            const float s1 = stddev_[1];
            const float s2 = stddev_[2];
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
        return Status::Ok();
    } catch (const std::exception& e) {
        return {StatusCode::kInternal, e.what()};
    } catch (...) {
        return {StatusCode::kInternal, "unknown exception in ModelInputPreprocessor::preprocess"};
    }
}

}  // namespace oi
