// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "oi/registry.h"

#include <algorithm>
#include <cstddef>
#include <exception>
#include <mutex>
#include <set>
#include <string>
#include <utility>
#include <variant>

#include "oi/license_policy.h"

namespace oi {

namespace {

constexpr char kBackendPrefix[] = "infer.";
constexpr std::size_t kBackendPrefixLen = sizeof(kBackendPrefix) - 1;
constexpr char kAutoBackend[] = "auto";
constexpr char kCameraDriverPrefix[] = "acquire.";
constexpr std::size_t kCameraDriverPrefixLen = sizeof(kCameraDriverPrefix) - 1;

// 参数的可选值（ParamDef::choices）：只给字符串参数，值不重复，默认值是其中之一。
Status checkParamChoices(const OperatorInfo& info) {
    for (const ParamDef& def : info.params) {
        if (def.choices.empty()) continue;
        const std::string where = "operator '" + info.name + "' parameter '" + def.name + "'";
        const std::string* default_value = std::get_if<std::string>(&def.default_value);
        if (default_value == nullptr) {
            return {StatusCode::kInvalidArgument,
                    where + ": choices are only for string parameters"};
        }
        std::set<std::string> seen;
        for (const ParamChoice& choice : def.choices) {
            if (!seen.insert(choice.value).second) {
                return {StatusCode::kInvalidArgument,
                        where + ": duplicate choice \"" + choice.value + "\""};
            }
        }
        if (seen.count(*default_value) == 0) {
            return {StatusCode::kInvalidArgument,
                    where + ": default value \"" + *default_value + "\" is not one of the choices"};
        }
    }
    return Status::Ok();
}

}  // namespace

Status Registry::put(OperatorFactory factory, bool may_replace) {
    if (!factory) return {StatusCode::kInvalidArgument, "null operator factory"};
    OperatorInfo info;
    {
        auto probe = factory();
        if (!probe) return {StatusCode::kInvalidArgument, "operator factory returned null"};
        info = probe->info();
    }

    if (info.name.empty()) return {StatusCode::kInvalidArgument, "operator has no name"};
    if (evaluateLicense(info.license) == LicenseDecision::kDenied) {
        return {StatusCode::kPermissionDenied,
                "operator '" + info.name + "' declares license '" + info.license +
                    "', which does not allow closed-source commercial use"};
    }
    Status st = checkParamChoices(info);
    if (!st.ok()) return st;

    const std::string key = info.name;
    Entry entry{std::move(info), std::move(factory)};
    std::lock_guard<std::mutex> lock(entries_mutex_);
    auto it = entries_.find(key);
    if (it == entries_.end()) {
        entries_.emplace(key, std::move(entry));
        return Status::Ok();
    }
    if (!may_replace) {
        return {StatusCode::kAlreadyExists, "operator '" + key + "' already registered"};
    }
    // 旧的留到放开锁以后再析构：它的工厂带着自己的数据。
    std::swap(it->second, entry);
    return Status::Ok();
}

Status Registry::add(OperatorFactory factory) { return put(std::move(factory), false); }

Status Registry::replace(OperatorFactory factory) { return put(std::move(factory), true); }

bool Registry::remove(const std::string& name) {
    std::map<std::string, Entry>::node_type removed;  // 放开锁以后再析构
    std::lock_guard<std::mutex> lock(entries_mutex_);
    removed = entries_.extract(name);
    return !removed.empty();
}

std::unique_ptr<IOperator> Registry::create(const std::string& name) const {
    OperatorFactory factory;
    {
        std::lock_guard<std::mutex> lock(entries_mutex_);
        auto it = entries_.find(name);
        if (it == entries_.end()) return nullptr;
        factory = it->second.factory;
    }
    return factory();
}

std::vector<OperatorInfo> Registry::list() const {
    std::lock_guard<std::mutex> lock(entries_mutex_);
    std::vector<OperatorInfo> out;
    out.reserve(entries_.size());
    for (const auto& kv : entries_) out.push_back(kv.second.info);
    return out;
}

Status Registry::addBackend(BackendFactory factory) {
    if (factory == nullptr) return {StatusCode::kInvalidArgument, "null backend factory"};
    BackendInfo info;
    try {
        auto probe = factory();
        if (!probe) return {StatusCode::kInvalidArgument, "backend factory returned null"};
        info = probe->info();
    } catch (const std::exception& e) {
        return {StatusCode::kInternal, std::string("backend factory threw: ") + e.what()};
    } catch (...) {
        return {StatusCode::kInternal, "backend factory threw an unknown exception"};
    }

    if (info.name.size() <= kBackendPrefixLen || info.name.rfind(kBackendPrefix, 0) != 0) {
        return {StatusCode::kInvalidArgument,
                "backend name '" + info.name + "' must start with \"infer.\""};
    }
    if (evaluateLicense(info.license) == LicenseDecision::kDenied) {
        return {StatusCode::kPermissionDenied,
                "backend '" + info.name + "' declares license '" + info.license +
                    "', which does not allow closed-source commercial use"};
    }
    if (backends_.count(info.name)) {
        return {StatusCode::kAlreadyExists, "backend '" + info.name + "' already registered"};
    }
    std::string key = info.name;
    backends_.emplace(std::move(key), BackendEntry{std::move(info), factory});
    return Status::Ok();
}

std::vector<const Registry::BackendEntry*> Registry::backendsByPriority() const {
    std::vector<const BackendEntry*> sorted;
    sorted.reserve(backends_.size());
    for (const auto& kv : backends_) sorted.push_back(&kv.second);
    // backends_ 按名字有序，稳定排序后同优先级仍按名字。
    std::stable_sort(sorted.begin(), sorted.end(),
                     [](const BackendEntry* a, const BackendEntry* b) {
                         return a->info.priority > b->info.priority;
                     });
    return sorted;
}

Status Registry::createBackend(const std::string& name,
                               std::unique_ptr<IInferenceBackend>* out) const {
    if (out == nullptr) return {StatusCode::kInvalidArgument, "null output for createBackend"};
    out->reset();

    // 创建一个实例并检查它在本机是否可用；可用时交给 *out。
    auto tryCreate = [out](const BackendEntry& entry) -> Status {
        try {
            std::unique_ptr<IInferenceBackend> backend = entry.factory();
            if (!backend) {
                return {StatusCode::kInternal,
                        "backend factory for '" + entry.info.name + "' returned null"};
            }
            if (!backend->available()) {
                return {StatusCode::kUnavailable,
                        "backend '" + entry.info.name + "' is not available on this machine"};
            }
            *out = std::move(backend);
            return Status::Ok();
        } catch (const std::exception& e) {
            return {StatusCode::kInternal,
                    "backend '" + entry.info.name + "' threw: " + std::string(e.what())};
        } catch (...) {
            return {StatusCode::kInternal,
                    "backend '" + entry.info.name + "' threw an unknown exception"};
        }
    };

    if (name == kAutoBackend) {
        if (backends_.empty()) {
            return {StatusCode::kUnavailable, "no inference backend is registered"};
        }
        std::string tried;
        for (const BackendEntry* entry : backendsByPriority()) {
            Status st = tryCreate(*entry);
            if (st.ok()) return st;
            if (!tried.empty()) tried += "; ";
            tried += st.message();
        }
        return {StatusCode::kUnavailable, "no available inference backend (" + tried + ")"};
    }

    auto it = backends_.find(name);
    if (it == backends_.end()) {
        return {StatusCode::kNotFound, "unknown inference backend '" + name + "'"};
    }
    return tryCreate(it->second);
}

std::vector<BackendInfo> Registry::listBackends() const {
    std::vector<BackendInfo> out;
    out.reserve(backends_.size());
    for (const BackendEntry* entry : backendsByPriority()) out.push_back(entry->info);
    return out;
}

Status Registry::addCameraDriver(CameraDriverFactory factory) {
    if (factory == nullptr) return {StatusCode::kInvalidArgument, "null camera driver factory"};
    CameraDriverInfo info;
    try {
        auto probe = factory();
        if (!probe) return {StatusCode::kInvalidArgument, "camera driver factory returned null"};
        info = probe->info();
    } catch (const std::exception& e) {
        return {StatusCode::kInternal, std::string("camera driver factory threw: ") + e.what()};
    } catch (...) {
        return {StatusCode::kInternal, "camera driver factory threw an unknown exception"};
    }

    if (info.name.size() <= kCameraDriverPrefixLen ||
        info.name.rfind(kCameraDriverPrefix, 0) != 0) {
        return {StatusCode::kInvalidArgument,
                "camera driver name '" + info.name + "' must start with \"acquire.\""};
    }
    if (evaluateLicense(info.license) == LicenseDecision::kDenied) {
        return {StatusCode::kPermissionDenied,
                "camera driver '" + info.name + "' declares license '" + info.license +
                    "', which does not allow closed-source commercial use"};
    }
    if (camera_drivers_.count(info.name)) {
        return {StatusCode::kAlreadyExists, "camera driver '" + info.name + "' already registered"};
    }
    std::string key = info.name;
    camera_drivers_.emplace(std::move(key), CameraDriverEntry{std::move(info), factory});
    return Status::Ok();
}

Status Registry::createCameraDriver(const std::string& name,
                                    std::unique_ptr<ICameraDriver>* out) const {
    if (out == nullptr) {
        return {StatusCode::kInvalidArgument, "null output for createCameraDriver"};
    }
    out->reset();
    auto it = camera_drivers_.find(name);
    if (it == camera_drivers_.end()) {
        return {StatusCode::kNotFound, "unknown camera driver '" + name + "'"};
    }
    try {
        std::unique_ptr<ICameraDriver> driver = it->second.factory();
        if (!driver) {
            return {StatusCode::kInternal,
                    "camera driver factory for '" + name + "' returned null"};
        }
        if (!driver->available()) {
            return {StatusCode::kUnavailable,
                    "camera driver '" + name + "' is not available on this machine"};
        }
        *out = std::move(driver);
        return Status::Ok();
    } catch (const std::exception& e) {
        return {StatusCode::kInternal,
                "camera driver '" + name + "' threw: " + std::string(e.what())};
    } catch (...) {
        return {StatusCode::kInternal, "camera driver '" + name + "' threw an unknown exception"};
    }
}

std::vector<CameraDriverInfo> Registry::listCameraDrivers() const {
    std::vector<CameraDriverInfo> out;
    out.reserve(camera_drivers_.size());
    for (const auto& kv : camera_drivers_) out.push_back(kv.second.info);
    return out;
}

}  // namespace oi
