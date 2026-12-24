// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 模型元数据 model.json：每个导出的 ONNX 模型旁边都有一个，写明输入尺寸、预处理方式和类别名。
// 本文件是契约文件（见 AGENTS.md 第 3 节）。格式与 python/oi_tools/model_meta.py
// 相同，两边要一起改； 格式说明见 docs/ARCHITECTURE.md 的“模型元数据 model.json”一节。
#pragma once

#include <string>
#include <vector>

#include "oi/status.h"

namespace oi {

// model.json 的格式版本。
constexpr int kModelMetaSchemaVersion = 2;

// model.json 的内容。成员名与 JSON 的键相同，只有 stddev 对应键 "std"。
struct ModelMeta {
    std::string name;
    // "detect"、"segment"、"anomaly"、"classify"、"text_detect"（找文字行）或
    // "text_recognize"（读一行文字）。
    std::string task;
    // 模型结构，例如 "rf-detr-medium"。算子用它确认模型的输出格式。
    std::string architecture;
    // 权重的 SPDX 许可证表达式。
    std::string license;
    // 权重的来源（下载地址、预训练和训练数据），可为空。
    std::string source;
    // 模型输入的宽、高和通道数。resize 不是 "stretch" 时，不固定的那一边写最大能用多少。
    int input_width = 0;
    int input_height = 0;
    int input_channels = 3;
    // 模型要的通道顺序："rgb"、"bgr"（3 通道）或 "gray"（1 通道）。
    std::string color = "rgb";
    // 缩放方式，都是双线性、像素中心对齐、不做抗锯齿（与 OpenCV 的 INTER_LINEAR 相同）：
    //   "stretch"：不保持长宽比，缩放到 input_width × input_height；
    //   "keep_ratio"：保持长宽比，长边由算子定，不超过 input_width、input_height，两边各取最近的
    //       32 的倍数。task 是 "text_detect" 时必须是它，别的任务不能用；
    //   "fit_height"：高缩放到 input_height，宽按同一比例，不超过 input_width，右边不够的在归一化
    //       之后补 0。task 是 "text_recognize" 时必须是它，别的任务不能用。
    std::string resize = "stretch";
    // 归一化：像素值先换算到 0~1（见 docs/ARCHITECTURE.md），再按通道算 (x - mean) / std。
    std::vector<double> mean{0.485, 0.456, 0.406};
    std::vector<double> stddev{0.229, 0.224, 0.225};
    // 按模型输出的类别槽位排列的类别名，下标就是槽位号。空字符串表示这个槽位不用，落在上面的结果不报告。
    // "text_recognize" 是字表，每个槽位一个字，槽位 0 是空字符串（CTC 的空白）。
    std::vector<std::string> classes;
    // 检测和分割：按得分从高到低最多取多少个结果，再按阈值过滤。0 表示不限制。
    int max_detections = 0;
    // 至少 17；"text_detect"、"text_recognize" 直接用发布方给的 ONNX，至少 11。
    int onnx_opset = 17;
    int schema_version = kModelMetaSchemaVersion;
    // 为 true 时只能用来开发测试，不能交付（例如官方预训练权重转出的模型）。
    // 算子不看它，由界面标出来。
    bool evaluation_only = false;
};

// 解析 model.json 的文本并检查内容（与 Python 的 ModelMeta.validate 规则相同）。
// 失败时 *out 保持不变，返回 kInvalidArgument，消息写明原因，JSON 语法错误带行号和列号。
Status parseModelMeta(const std::string& json_text, ModelMeta* out);

// 读取 model.json，路径是 UTF-8。文件打不开时返回 kNotFound。
Status loadModelMetaFile(const std::string& utf8_path, ModelMeta* out);

}  // namespace oi
