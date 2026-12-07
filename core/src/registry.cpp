// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "oi/registry.h"

#include "oi/license_policy.h"

namespace oi {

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

}  // namespace oi
