// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 训练和转换能用的公开权重（docs/api/service-api.md 3.21）。清单写死在程序里：地址和校验值跟着软件走，
// 界面不能自己加。下好的放在训练目录的 weights/ 里。
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "api_json.h"

namespace oi {
namespace station {

struct WeightAsset {
    std::string id;
    std::string use;                 // "init"、"convert" 或 "annotate"
    std::vector<std::string> tasks;  // "detect"、"segment"、"anomaly"
    std::string variant;             // 模型尺寸，不分尺寸的为空
    std::string license;
    bool evaluation_only = false;  // 只能用来开发测试
    // 不为空时要用户自己向发布方申请、下载，再从文件导入；导入前要看过并同意的许可证在这个网址。
    std::string license_url;
    bool can_find = false;         // 标注助手用它能找出同一张图里相同的
    std::string page;              // 给人看的网页
    std::string url;               // 从哪下载
    std::string file;              // 存成什么名字
    std::uint64_t size_bytes = 0;  // 不知道时为 0
    std::string algorithm;         // 校验值是哪一种："sha256" 或 "md5"
    std::string digest;            // 小写十六进制
};

const std::vector<WeightAsset>& weightAssets();

// 不认识时返回空指针。
const WeightAsset* findWeightAsset(const std::string& id);
// 缺陷检测用哪个编码器只看尺寸，用户不用选。
const WeightAsset& anomalyWeights(const std::string& variant);

// 检测、分割（不含付费许可的检测 XL、2XL）和缺陷检测的模型尺寸。
// convertDetectVariants 只含能转换的 RF-DETR 检测尺寸（D-FINE 只能训练，不能转换）。
const std::vector<std::string>& detectVariants();
const std::vector<std::string>& convertDetectVariants();
const std::vector<std::string>& segmentVariants();
const std::vector<std::string>& anomalyVariants();

bool isDFineVariant(const std::string& variant);
// 任务与尺寸对应的 model.json architecture 字段（接口文档 3.22）。
std::string modelArchitecture(const std::string& task, const std::string& variant);

// 3.21 的权重对象。
Json weightJson(const WeightAsset& asset, bool ready);

}  // namespace station
}  // namespace oi
