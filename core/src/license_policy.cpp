// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#include "oi/license_policy.h"

#include <algorithm>
#include <set>
#include <vector>

namespace oi {
namespace {

// 必须与 third_party/license_policy.json 一致（tools/check_licenses.py 会检查）。
// BEGIN-ALLOWED
const std::set<std::string> kAllowed = {
    "Apache-2.0",
    "MIT",
    "BSD-2-Clause",
    "BSD-3-Clause",
    "ISC",
    "Zlib",
    "BSL-1.0",
    "MPL-2.0",
    "PSF-2.0",
    "Unlicense",
    "CC0-1.0",
    "IJG",
    "libpng-2.0",
    "curl",      // curl 的许可证（ONNX Runtime 官方包为遥测静态链接了 libcurl）
    "blessing",  // SQLite 的公有领域声明（同上）
    "LicenseRef-OpenInspect-Commercial",
    "LicenseRef-NVIDIA-TensorRT",
    "LicenseRef-NVIDIA-TensorRT-RTX",  // TensorRT for RTX，用户自己下载，不随软件分发（任务 033）
    "LicenseRef-Microsoft-VC-Redist",  // 微软 VC++ 运行库，随 Windows 安装包分发（任务 025）
    "LicenseRef-GenTL-Producer",  // 相机厂商的 GenTL 驱动，用户自己装，不随软件分发（任务 043）
};
// END-ALLOWED
// BEGIN-DYNAMIC-ONLY
const std::set<std::string> kDynamicOnly = {
    "LGPL-2.0-or-later",
    "LGPL-2.1-only",
    "LGPL-2.1-or-later",
    "LGPL-3.0-only",
    "LGPL-3.0-or-later",
};
// END-DYNAMIC-ONLY

std::string trim(const std::string& s) {
    const char* ws = " \t()";
    auto b = s.find_first_not_of(ws);
    if (b == std::string::npos) return "";
    auto e = s.find_last_not_of(ws);
    return s.substr(b, e - b + 1);
}

std::vector<std::string> split(const std::string& s, const std::string& sep) {
    std::vector<std::string> parts;
    std::size_t start = 0;
    for (auto pos = s.find(sep); pos != std::string::npos; pos = s.find(sep, start)) {
        parts.push_back(s.substr(start, pos - start));
        start = pos + sep.size();
    }
    parts.push_back(s.substr(start));
    return parts;
}

LicenseDecision single(const std::string& id) {
    if (kAllowed.count(id)) return LicenseDecision::kAllowed;
    if (kDynamicOnly.count(id)) return LicenseDecision::kAllowedDynamicOnly;
    return LicenseDecision::kDenied;  // AGPL、GPL、SSPL、*-NC-*、未知、空字符串等
}

}  // namespace

// 支持单层的 "A OR B" 和 "A AND B" 表达式（不支持嵌套）。
LicenseDecision evaluateLicense(const std::string& spdx_expression) {
    const std::string expr = trim(spdx_expression);
    if (expr.empty()) return LicenseDecision::kDenied;

    if (expr.find(" OR ") != std::string::npos) {
        LicenseDecision best = LicenseDecision::kDenied;
        for (const auto& alt : split(expr, " OR ")) {
            auto d = single(trim(alt));
            if (d == LicenseDecision::kAllowed) return d;
            if (d == LicenseDecision::kAllowedDynamicOnly) best = d;
        }
        return best;
    }
    LicenseDecision worst = LicenseDecision::kAllowed;
    for (const auto& part : split(expr, " AND ")) {
        auto d = single(trim(part));
        if (d == LicenseDecision::kDenied) return d;
        if (d == LicenseDecision::kAllowedDynamicOnly) worst = d;
    }
    return worst;
}

}  // namespace oi
