// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "ocr_model.h"

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <system_error>
#include <utility>

#include "oi/license_policy.h"
#include "oi/platform.h"
#include "oi/select_backend.h"

namespace fs = std::filesystem;

namespace oi_read_ocr {
namespace {

// 用来找插件自己所在的目录。
const char kAnchor = 0;

}  // namespace

oi::Status bundledModelPath(const std::string& tier, const std::string& kind, std::string* path) {
    const std::string plugin = oi::modulePath(&kAnchor);
    const std::string name = "PP-OCRv6_" + tier + "_" + kind;
    const fs::path file =
        fs::u8path(plugin).parent_path() / "ocr_models" / fs::u8path(name) / "model.onnx";
    std::error_code ec;
    if (plugin.empty() || !fs::is_regular_file(file, ec)) {
        return {oi::StatusCode::kNotFound,
                "the bundled text model " + name + " is not installed (" + file.u8string() +
                    "); run the installer again and select the text recognition models"};
    }
    *path = file.u8string();
    return oi::Status::Ok();
}

oi::Status loadOcrMeta(const std::string& onnx_path, const std::string& task, oi::ModelMeta* meta) {
    const std::string meta_path = (fs::u8path(onnx_path).parent_path() / "model.json").u8string();
    oi::ModelMeta loaded;
    const oi::Status st = oi::loadModelMetaFile(meta_path, &loaded);
    if (!st.ok()) return st;
    if (loaded.task != task) {
        return {oi::StatusCode::kInvalidArgument,
                meta_path + ": task must be \"" + task + "\", got \"" + loaded.task + "\""};
    }
    if (loaded.color != "bgr") {
        return {oi::StatusCode::kInvalidArgument,
                meta_path + ": color must be \"bgr\", got \"" + loaded.color + "\""};
    }
    // 按 AGENTS.md 第 1 节第 7 条，运行时加载的模型同样经过许可证闸门检查。
    if (oi::evaluateLicense(loaded.license) == oi::LicenseDecision::kDenied) {
        return {oi::StatusCode::kPermissionDenied,
                "model '" + loaded.name + "' declares license '" + loaded.license +
                    "', which does not allow closed-source commercial use"};
    }
    *meta = std::move(loaded);
    return oi::Status::Ok();
}

oi::Status loadOcrBackend(const BackendChoice& choice, const std::string& onnx_path,
                          const std::vector<std::int64_t>& static_shape,
                          std::unique_ptr<oi::IInferenceBackend>* out, bool* fixed) {
    if (choice.registry == nullptr) {
        return {oi::StatusCode::kFailedPrecondition,
                "read.ocr needs a host registry (call setHost or run inside oi::Flow)"};
    }
    std::unique_ptr<oi::IInferenceBackend> backend;
    oi::Status st = oi::selectBackend(*choice.registry, choice.backend, choice.device, &backend);
    if (!st.ok()) return st;

    oi::ModelSpec spec;
    spec.onnx_path = onnx_path;
    spec.meta_path = (fs::u8path(onnx_path).parent_path() / "model.json").u8string();
    spec.device = choice.device;
    spec.static_shapes = {static_shape};
    st = backend->load(spec);
    if (!st.ok()) return st;

    const std::vector<oi::TensorDesc> inputs = backend->inputs();
    if (inputs.size() != 1 || backend->outputs().size() != 1) {
        return {oi::StatusCode::kInvalidArgument,
                onnx_path + ": a text model must have one input and one output"};
    }
    const std::vector<std::int64_t>& shape = inputs[0].shape;
    bool matches = shape.size() == static_shape.size();
    for (std::size_t i = 0; matches && i < shape.size(); ++i) {
        matches = shape[i] == -1 || shape[i] == static_shape[i];
    }
    if (!matches) {
        return {oi::StatusCode::kInvalidArgument,
                onnx_path + ": the model input is not a batch of 3-channel images of any width"};
    }
    // 批大小总是 1，只看高和宽。
    *fixed = shape[2] != -1 && shape[3] != -1;
    *out = std::move(backend);
    return oi::Status::Ok();
}

void BgrNormalizer::init(const oi::ModelMeta& meta) {
    for (std::size_t c = 0; c < 3; ++c) {
        for (int i = 0; i < 256; ++i) {
            table_[c][i] = static_cast<float>((i / 255.0 - meta.mean[c]) / meta.stddev[c]);
        }
    }
}

void BgrNormalizer::write(const cv::Mat& bgr, int height, int width, oi::Tensor* out) const {
    const std::size_t plane = static_cast<std::size_t>(height) * static_cast<std::size_t>(width);
    out->shape = {1, 3, height, width};
    out->data.resize(plane * 3);
    const int cols = std::min(bgr.cols, width);
    for (int y = 0; y < height; ++y) {
        const std::size_t offset = static_cast<std::size_t>(y) * static_cast<std::size_t>(width);
        float* rows[3];
        for (std::size_t c = 0; c < 3; ++c) rows[c] = out->data.data() + c * plane + offset;
        int filled = 0;
        if (y < bgr.rows) {
            const std::uint8_t* src = bgr.ptr<std::uint8_t>(y);
            for (; filled < cols; ++filled, src += 3) {
                rows[0][filled] = table_[0][src[0]];
                rows[1][filled] = table_[1][src[1]];
                rows[2][filled] = table_[2][src[2]];
            }
        }
        for (float* row : rows) std::fill(row + filled, row + width, 0.0f);
    }
}

}  // namespace oi_read_ocr
