// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "oi/camera.h"
#include "oi/inference.h"
#include "oi/operator.h"

namespace oi {

// 保存本进程已知的全部算子类型、推理后端和相机驱动。插件在入口函数里向它注册。
// 算子可以在运行时增减（界面里存了、删了一个 Python 算子，任务 045），“算子”这一节的函数都能在几个
// 线程里同时调用。推理后端和相机驱动只在启动时、一个线程里注册，之后只读。
class Registry {
public:
    // ---- 算子 ----

    // 拒绝重名的算子，以及声明的许可证不符合许可证策略的算子。
    Status add(OperatorFactory factory);

    // 同名的算子换成新的，没有就加上。检查同 add()，不通过时原来的照旧。
    // 以前 create() 出来的实例不受影响，接着用旧的。
    Status replace(OperatorFactory factory);

    // 去掉一个算子，返回原来有没有。以前 create() 出来的实例不受影响。
    bool remove(const std::string& name);

    // 没有这个名字时返回空指针。
    std::unique_ptr<IOperator> create(const std::string& name) const;
    // 按名字排序。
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
    Status put(OperatorFactory factory, bool may_replace);

    mutable std::mutex entries_mutex_;  // 只管 entries_；造实例、调 info() 时不拿着
    std::map<std::string, Entry> entries_;
    std::map<std::string, BackendEntry> backends_;
    std::map<std::string, CameraDriverEntry> camera_drivers_;

    std::vector<const BackendEntry*> backendsByPriority() const;
};

}  // namespace oi
