// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 算子读参数：检查类型和范围，不对时返回带参数名的错误。没给的参数用默认值，整数可以当小数用。
#pragma once

#include <cmath>
#include <cstdint>
#include <sstream>
#include <string>
#include <utility>
#include <variant>

#include "oi/operator.h"

namespace oi {

// 不常改的参数：界面的参数面板里默认收起。
inline ParamDef advancedParam(ParamDef def) {
    def.advanced = true;
    return def;
}

inline Status paramError(const char* key, const std::string& what) {
    return {StatusCode::kInvalidArgument, std::string("parameter '") + key + "' " + what};
}

inline Status paramRangeError(const char* key, double lo, double hi) {
    std::ostringstream text;
    text << "must be in [" << lo << ", " << hi << "]";
    return paramError(key, text.str());
}

inline Status readParam(const Params& params, const char* key, const std::string& fallback,
                        std::string* out) {
    const auto it = params.find(key);
    if (it == params.end()) {
        *out = fallback;
        return Status::Ok();
    }
    const auto* value = std::get_if<std::string>(&it->second);
    if (value == nullptr) return paramError(key, "must be a string");
    *out = *value;
    return Status::Ok();
}

inline Status readParam(const Params& params, const char* key, bool fallback, bool* out) {
    const auto it = params.find(key);
    if (it == params.end()) {
        *out = fallback;
        return Status::Ok();
    }
    const auto* value = std::get_if<bool>(&it->second);
    if (value == nullptr) return paramError(key, "must be true or false");
    *out = *value;
    return Status::Ok();
}

inline Status readParam(const Params& params, const char* key, double fallback, double lo,
                        double hi, double* out) {
    double value = fallback;
    const auto it = params.find(key);
    if (it != params.end()) {
        if (const auto* d = std::get_if<double>(&it->second)) {
            value = *d;
        } else if (const auto* n = std::get_if<std::int64_t>(&it->second)) {
            value = static_cast<double>(*n);
        } else {
            return paramError(key, "must be a number");
        }
    }
    if (!std::isfinite(value) || value < lo || value > hi) return paramRangeError(key, lo, hi);
    *out = value;
    return Status::Ok();
}

inline Status readParam(const Params& params, const char* key, std::int64_t fallback,
                        std::int64_t lo, std::int64_t hi, std::int64_t* out) {
    std::int64_t value = fallback;
    const auto it = params.find(key);
    if (it != params.end()) {
        const auto* n = std::get_if<std::int64_t>(&it->second);
        if (n == nullptr) return paramError(key, "must be an integer");
        value = *n;
    }
    if (value < lo || value > hi) {
        return paramRangeError(key, static_cast<double>(lo), static_cast<double>(hi));
    }
    *out = value;
    return Status::Ok();
}

}  // namespace oi
