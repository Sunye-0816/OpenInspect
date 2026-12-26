// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "training_weights.h"

#include <algorithm>

namespace oi {
namespace station {
namespace {

// RF-DETR 官方权重：文件名、地址和 MD5 照 rfdetr 1.14.0 的 assets/model_weights.py，升级 rfdetr 时
// 一起核对。它的预训练数据限学术用途，所以只能用来开发测试（third_party/dependencies.json）。
WeightAsset official(const std::string& task, const std::string& variant, const std::string& url,
                     const std::string& file, const std::string& md5) {
    WeightAsset a;
    a.id = "rf-detr-" + variant + "-coco";
    a.use = "convert";
    a.tasks = {task};
    a.variant = variant;
    a.license = "Apache-2.0";
    a.evaluation_only = true;
    a.page = "https://github.com/roboflow/rf-detr";
    a.url = "https://repo.roboflow.com/rfdetr/" + url;
    a.file = file;
    a.algorithm = "md5";
    a.digest = md5;
    return a;
}

// D-FINE 在 COCO 上从头训练的权重，版本和 SHA256 同 python/oi_tools/train_dfine.py 的
// COCO_WEIGHTS。
WeightAsset dfineCoco(const std::string& id, const std::string& variant,
                      const std::string& repository, const std::string& revision,
                      std::uint64_t size_bytes, const std::string& sha256) {
    WeightAsset a;
    a.id = id;
    a.use = "init";
    a.tasks = {"detect"};
    a.variant = variant;
    a.license = "Apache-2.0";
    a.page = "https://huggingface.co/ustc-community/" + repository;
    a.url = a.page + "/resolve/" + revision + "/model.safetensors";
    a.file = id + ".safetensors";
    a.size_bytes = size_bytes;
    a.algorithm = "sha256";
    a.digest = sha256;
    return a;
}

// 缺陷检测的编码器：timm 发布的带寄存器的 DINOv2，和 python/oi_tools/train_dinomaly.py 的 ENCODERS
// 一致。
WeightAsset anomalyEncoder(const std::string& variant, const std::string& revision,
                           std::uint64_t size_bytes, const std::string& sha256) {
    WeightAsset a;
    a.id = "dinov2-reg-" + variant;
    a.use = "init";
    a.tasks = {"anomaly"};
    a.variant = variant;
    a.license = "Apache-2.0";
    a.page = "https://huggingface.co/timm/vit_" + variant + "_patch14_reg4_dinov2.lvd142m";
    a.url = a.page + "/resolve/" + revision + "/model.safetensors";
    a.file = a.id + ".safetensors";
    a.size_bytes = size_bytes;
    a.algorithm = "sha256";
    a.digest = sha256;
    return a;
}

// 标注助手的模型，登记在 third_party/dependencies.json。只用来标注，不训练、不转换。
WeightAsset annotator(const std::string& id, const std::string& repository,
                      const std::string& revision, std::uint64_t size_bytes,
                      const std::string& sha256) {
    WeightAsset a;
    a.id = id;
    a.use = "annotate";
    a.tasks = {"detect", "segment"};
    a.license = "Apache-2.0";
    a.page = "https://huggingface.co/facebook/" + repository;
    a.url = a.page + "/resolve/" + revision + "/model.safetensors";
    a.file = id + ".safetensors";
    a.size_bytes = size_bytes;
    a.algorithm = "sha256";
    a.digest = sha256;
    return a;
}

std::vector<WeightAsset> makeAssets() {
    // 版本和 SHA256 同 python/oi_tools/rfdetr_init.py。
    WeightAsset dinov2;
    dinov2.id = "dinov2-small";
    dinov2.use = "init";
    dinov2.tasks = {"detect", "segment"};
    dinov2.license = "Apache-2.0";
    dinov2.page = "https://huggingface.co/facebook/dinov2-small";
    dinov2.url =
        dinov2.page + "/resolve/ed25f3a31f01632728cabb09d1542f84ab7b0056/model.safetensors";
    dinov2.file = "dinov2-small.safetensors";
    dinov2.size_bytes = 88249960;
    dinov2.algorithm = "sha256";
    dinov2.digest = "ae1e99fcefd534ed978cdeb8326f08030c96e28b7a81ffcbc98a857c84d14be1";
    WeightAsset sam3 =
        annotator("sam3", "sam3", "3c879f39826c281e95690f02c7821c4de09afae7", 3439938512,
                  "6d06f0a5f84e435071fe6603e61d0b4cc7b40e0d39d487cfd4d67d8cc11cc14a");
    sam3.can_find = true;
    sam3.license = "LicenseRef-Meta-SAM";
    sam3.license_url = "https://github.com/facebookresearch/sam3/blob/main/LICENSE";
    return {
        dinov2,
        dfineCoco("d-fine-nano-coco", "d-fine-nano", "dfine-nano-coco",
                  "066438d3d8f0da137a37b38fdf3368fd4afceced", 15278996,
                  "19e06bdc873da819920a8d373b879721a5b9759d822f8213220bb09abbdab58b"),
        dfineCoco("d-fine-small-coco", "d-fine-small", "dfine-small-coco",
                  "f79e65b5fbb33ceb9d3ebba042955d7410c608f8", 41497620,
                  "a144baff3a27bfd538fe37b11fa8d4fca5744b8c054b5301e7c699a1379cd18f"),
        anomalyEncoder("small", "c04b5193082a8d5b0c4856c7937384a48136c5de", 88245200,
                       "dca70548ecd7b03ffba6172c4db403014511b5ee6073f9fca72ba9e6e602a25d"),
        anomalyEncoder("base", "3b06466a5548c52b8b98822e1390987695fcbf82", 346344168,
                       "c24ecfb4a1d8ca79193f6b9efcffc461872a09ddac43a0931357e4802931a006"),
        anomalyEncoder("large", "f3c408e77602bb412aa65fb03dfa0d5f95cb3832", 1217515128,
                       "c893d72294d4c327e631ff92f428dbc14c4f93cb5581b6c5f9d89bb5d17def27"),
        official("detect", "nano", "nano_coco/checkpoint_best_regular.pth", "rf-detr-nano.pth",
                 "fb6504cce7fbdc783f7a46991f07639f"),
        official("detect", "small", "small_coco/checkpoint_best_regular.pth", "rf-detr-small.pth",
                 "fb37061c1af7bace359c91b723a8d5c1"),
        official("detect", "medium", "medium_coco/checkpoint_best_regular.pth",
                 "rf-detr-medium.pth", "7223f764a87b863f02eb8d52bf0ce2ee"),
        official("detect", "large", "rf-detr-large-2026.pth", "rf-detr-large-2026.pth",
                 "5cb72153541cbcb9aa6efa26222acc75"),
        official("segment", "seg-nano", "rf-detr-seg-n-ft.pth", "rf-detr-seg-nano.pt",
                 "9995497791d0ff1664a1d9ddee9cfd20"),
        official("segment", "seg-small", "rf-detr-seg-s-ft.pth", "rf-detr-seg-small.pt",
                 "0a2a3006381d0c42853907e700eadd08"),
        official("segment", "seg-medium", "rf-detr-seg-m-ft.pth", "rf-detr-seg-medium.pt",
                 "a49af1562c3719227ad43d0ca53b4c7a"),
        official("segment", "seg-large", "rf-detr-seg-l-ft.pth", "rf-detr-seg-large.pt",
                 "275f7b094909544ed2841c94a677d07e"),
        official("segment", "seg-xlarge", "rf-detr-seg-xl-ft.pth", "rf-detr-seg-xlarge.pt",
                 "3693b35d0eea86ebb3e0444f4a611fba"),
        official("segment", "seg-2xlarge", "rf-detr-seg-2xl-ft.pth", "rf-detr-seg-xxlarge.pt",
                 "040bc3412af840fa8a47e0ff69b552ba"),
        annotator("sam2.1-tiny", "sam2.1-hiera-tiny", "de431c4043854a71d8101e17995dfe596bf101a5",
                  155908064, "48c14467e5cf9e51870511feb72c89688e82dd74523142c0538b663e193ac2a7"),
        annotator("sam2.1-base-plus", "sam2.1-hiera-base-plus",
                  "b7320756a13354e7530a63935656d35b2f91a290", 323476296,
                  "2012733a0de5d03efd1bba550a2847c4551be9ef2e0d497c83074df66189f780"),
        sam3,
    };
}

}  // namespace

const std::vector<WeightAsset>& weightAssets() {
    static const std::vector<WeightAsset> assets = makeAssets();
    return assets;
}

const WeightAsset* findWeightAsset(const std::string& id) {
    const auto& all = weightAssets();
    const auto it =
        std::find_if(all.begin(), all.end(), [&](const WeightAsset& a) { return a.id == id; });
    return it == all.end() ? nullptr : &*it;
}

const WeightAsset& anomalyWeights(const std::string& variant) {
    // patchcore-small 共用 Dinomaly small 的带寄存器 DINOv2 编码器。
    const std::string encoder = variant == "patchcore-small" ? "small" : variant;
    return *findWeightAsset("dinov2-reg-" + encoder);
}

const std::vector<std::string>& detectVariants() {
    static const std::vector<std::string> variants = {"nano",  "small",       "medium",
                                                      "large", "d-fine-nano", "d-fine-small"};
    return variants;
}

const std::vector<std::string>& convertDetectVariants() {
    static const std::vector<std::string> variants = {"nano", "small", "medium", "large"};
    return variants;
}

const std::vector<std::string>& segmentVariants() {
    static const std::vector<std::string> variants = {"seg-nano",  "seg-small",  "seg-medium",
                                                      "seg-large", "seg-xlarge", "seg-2xlarge"};
    return variants;
}

const std::vector<std::string>& anomalyVariants() {
    static const std::vector<std::string> variants = {"small", "base", "large", "patchcore-small"};
    return variants;
}

bool isDFineVariant(const std::string& variant) { return variant.rfind("d-fine-", 0) == 0; }

std::string modelArchitecture(const std::string& task, const std::string& variant) {
    if (task == "anomaly") {
        return variant == "patchcore-small" ? variant : "dinomaly-" + variant;
    }
    return isDFineVariant(variant) ? variant : "rf-detr-" + variant;
}

Json weightJson(const WeightAsset& asset, bool ready) {
    Json j;
    j["id"] = asset.id;
    j["use"] = asset.use;
    j["tasks"] = asset.tasks;
    j["variant"] = asset.variant.empty() ? Json(nullptr) : Json(asset.variant);
    j["license"] = asset.license;
    j["evaluation_only"] = asset.evaluation_only;
    if (!asset.license_url.empty()) {
        j["gated"] = true;
        j["license_url"] = asset.license_url;
    }
    j["url"] = asset.page;
    j["download_url"] = asset.url;
    j["size_bytes"] = asset.size_bytes == 0 ? Json(nullptr) : Json(asset.size_bytes);
    j["state"] = ready ? "ready" : "missing";
    return j;
}

}  // namespace station
}  // namespace oi
