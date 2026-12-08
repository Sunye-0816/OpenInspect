// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "oi/registry.h"

#include <algorithm>
#include <cstddef>
#include <exception>
#include <string>

#include "oi/license_policy.h"

namespace oi {

namespace {

constexpr char kBackendPrefix[] = "infer.";
constexpr std::size_t kBackendPrefixLen = sizeof(kBackendPrefix) - 1;
constexpr char kAutoBackend[] = "auto";

}  // namespace

Status Registry::add(OperatorFactory factory) {
    if (factory == nullptr) return {StatusCode::kInvalidArgument, "null operator factory"};
    auto probe = factory();
    if (!probe) return {StatusCode::kInvalidArgument, "operator factory returned null"};
    OperatorInfo info = probe->info();

    if (info.name.empty()) return {StatusCode::kInvalidArgument, "operator has no name"};
    if (evaluateLicense(info.license) == LicenseDecision::kDenied) {
        return {StatusCode::kPermissionDenied,
                "operator '" + info.name + "' declares license '" + info.license +
                    "', which does not allow closed-source commercial use"};
    }
    if (entries_.count(info.name)) {
        return {StatusCode::kAlreadyExists, "operator '" + info.name + "' already registered"};
    }
    std::string key = info.name;
    entries_.emplace(std::move(key), Entry{std::move(info), factory});
    return Status::Ok();
}

std::unique_ptr<IOperator> Registry::create(const std::string& name) const {
    auto it = entries_.find(name);
    return it == entries_.end() ? nullptr : it->second.factory();
}

std::vector<OperatorInfo> Registry::list() const {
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

}  // namespace oi
