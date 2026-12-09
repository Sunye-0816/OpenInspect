// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <map>
#include <memory>
#include <string>
#include <vector>

#include "oi/camera.h"
#include "oi/inference.h"
#include "oi/operator.h"

namespace oi {

// 保存本进程已知的全部算子类型、推理后端和相机驱动。插件在入口函数里向它注册。
class Registry {
public:
    // ---- 算子 ----

    // 拒绝重名的算子，以及声明的许可证不符合许可证策略的算子。
    Status add(OperatorFactory factory);

    std::unique_ptr<IOperator> create(const std::string& name) const;
    std::vector<OperatorInfo> list() const;

    // ---- 推理后端 ----

    // 拒绝重名的后端、名字不以 "infer." 开头的后端，以及许可证不符合许可证策略的后端。
    Status addBackend(BackendFactory factory);

    // name 为 "auto" 时按优先级从高到低（同优先级按名字）逐个创建，返回第一个 available() 的；
    // 否则按名字创建。没有这个名字返回 kNotFound；后端在本机不可用、或 "auto" 时一个可用的
    // 都没有，返回 kUnavailable。成功时 *out 是一个新实例，还没有 load()。
    Status createBackend(const std::string& name, std::unique_ptr<IInferenceBackend>* out) const;

    // 已注册的后端，顺序与 "auto" 的尝试顺序相同。
    std::vector<BackendInfo> listBackends() const;

    // ---- 相机驱动 ----

    // 拒绝重名的驱动、名字不以 "acquire." 开头的驱动，以及许可证不符合许可证策略的驱动。
    Status addCameraDriver(CameraDriverFactory factory);

    // 按名字创建一个驱动实例。没有这个名字返回 kNotFound；驱动在本机不可用（available() 为 false）
    // 返回 kUnavailable。
    Status createCameraDriver(const std::string& name, std::unique_ptr<ICameraDriver>* out) const;

    // 已注册的驱动，按名字排序。
    std::vector<CameraDriverInfo> listCameraDrivers() const;

private:
    struct Entry {
        OperatorInfo info;
        OperatorFactory factory;
    };
    struct BackendEntry {
        BackendInfo info;
        BackendFactory factory;
    };
    struct CameraDriverEntry {
        CameraDriverInfo info;
        CameraDriverFactory factory;
    };
    std::map<std::string, Entry> entries_;
    std::map<std::string, BackendEntry> backends_;
    std::map<std::string, CameraDriverEntry> camera_drivers_;

    std::vector<const BackendEntry*> backendsByPriority() const;
};

}  // namespace oi
