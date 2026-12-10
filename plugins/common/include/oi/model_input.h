// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 按 docs/ARCHITECTURE.md“模型元数据 model.json”的 4 步约定把 oi::Image 预处理成 NCHW FP32
// 模型输入张量，供检测、分割、缺陷等深度学习算子共用。CMake 目标：oi::model_input。
// init() 时按 ModelMeta 校验参数并预分配缩放中间图像和目标张量；run() 时复用成员缓冲区。
#pragma once

#include <cstddef>
#include <opencv2/core.hpp>
#include <string>
#include <vector>

#include "oi/inference.h"
#include "oi/model_meta.h"
#include "oi/status.h"
#include "oi/types.h"

namespace oi {

// 按 model.json 约定执行图像预处理的公共类（实例非线程安全，每个算子实例持有自己的一份）。
class ModelInputPreprocessor {
public:
    // 按 ModelMeta 校验输入配置（resize、color、通道数、宽高、mean、stddev）并预分配中间缓冲。
    // 若传入 out_tensor，会同时预填张量名、形状 [1, C, H, W] 并预分配 data 空间，避免 run() 分配。
    Status init(const ModelMeta& meta, const std::string& input_name = "input",
                Tensor* out_tensor = nullptr);

    // 把 image（支持 U8 / U16 / F32，1 / 3 / 4 通道）按 4 步约定写入 out_tensor：
    //   1. U8 除以 255；U16 先整除 257 再除以 255；F32 视为已在 0~1；
    //   2. 按 meta.color（rgb / bgr / gray）转换通道顺序和通道数，4 通道丢弃第 4 通道；
    //   3. stretch 双线性拉伸（cv::INTER_LINEAR，像素中心对齐、不抗锯齿）；
    //   4. 逐通道计算 (x - mean[c]) / stddev[c]，排成 NCHW float32。
    Status preprocess(const Image& image, Tensor* out_tensor);

    bool initialized() const noexcept { return initialized_; }
    std::size_t elementCount() const noexcept { return element_count_; }

private:
    bool initialized_ = false;
    int input_width_ = 0;
    int input_height_ = 0;
    int input_channels_ = 0;
    std::size_t element_count_ = 0;
    std::string input_name_;
    std::string color_;
    std::vector<float> mean_;
    std::vector<float> stddev_;

    // 预分配与热路径复用的中间图像缓冲。
    cv::Mat float_buf_;
    cv::Mat channel_buf_;
    cv::Mat resized_buf_;
};

}  // namespace oi
