// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// OpenVINO 推理后端实现（仅使用 OpenVINO C 接口，运行时按完整路径加载）。
// 拆为内部实现头文件以便插件入口与白盒单元测试（检查编译后模型的属性）共用同一份代码，
// 同时保证插件动态库只导出 oi_plugin_abi_version 与 oi_register_plugin 两个符号。
#pragma once

#include <openvino/c/openvino.h>

#include <cstdint>
#include <string>
#include <vector>

#include "oi/inference.h"

namespace oi {
namespace infer_openvino {

class OpenVinoBackend final : public oi::IInferenceBackend {
public:
    // runtime_dir 为空时（插件模式），按插件所在目录旁的 openvino/ 查找 C 运行库；
    // 白盒测试可显式传入插件旁的 openvino/ 目录路径。
    // 注意：一个进程只认第一次传进来的非空 runtime_dir。运行库加载和 ov_core 创建只做一次，
    // 之后的实例即使传了别的目录，也用第一次加载的运行库。
    explicit OpenVinoBackend(std::string runtime_dir = {});
    ~OpenVinoBackend() override;

    OpenVinoBackend(const OpenVinoBackend&) = delete;
    OpenVinoBackend& operator=(const OpenVinoBackend&) = delete;

    oi::BackendInfo info() const override;
    bool available() const override;
    oi::Status load(const oi::ModelSpec& spec) override;
    std::vector<oi::TensorDesc> inputs() const override;
    std::vector<oi::TensorDesc> outputs() const override;
    oi::Status infer(const std::vector<oi::Tensor>& inputs,
                     std::vector<oi::Tensor>* outputs) override;

    // 读取已编译模型的 OpenVINO 属性（调用 ov_compiled_model_get_property），供白盒测试核对。
    oi::Status getCompiledProperty(const std::string& key, std::string* value) const;

private:
    struct TensorMeta {
        std::string name;
        std::vector<std::int64_t> shape;  // 动态维度记为 -1
        ov_element_type_e elem_type = DYNAMIC;
    };

    std::string runtime_dir_;
    bool loaded_ = false;
    ov_compiled_model_t* compiled_model_ = nullptr;
    ov_infer_request_t* infer_request_ = nullptr;
    std::vector<TensorMeta> input_metas_;
    std::vector<TensorMeta> output_metas_;
    std::vector<oi::TensorDesc> input_descs_;
    std::vector<oi::TensorDesc> output_descs_;
    std::vector<std::vector<std::uint64_t>> input_scratch_;
};

}  // namespace infer_openvino
}  // namespace oi
