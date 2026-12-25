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
    "LicenseRef-User-Script",  // 用户自己写的 Python 算子，不随软件分发（任务 045）
    // 下面几条是随安装包带的 Python 运行环境里的（任务 045），条款都允许随闭源软件分发。
    "0BSD",                // numpy 的一部分、xz
    "bzip2-1.0.6",         // CPython 带的 bzip2
    "libtiff",             // OpenCV 的 Python 包里的 TIFF 编解码库
    "MIT-Modern-Variant",  // OpenCV 的 Python 包里的 HarfBuzz
    // GCC 的运行库，编进 numpy 带的 OpenBLAS 里。例外条款写明这样编出来的程序可以按自己的条款分发。
    // 只认这一种完整写法，GPL 本身和别的例外都不行。
    "GPL-3.0-or-later WITH GCC-exception-3.1",
    "LicenseRef-Intel-Simplified",  // OpenCV 的 Python 包里的英特尔 IPP，只有二进制，许可原样转发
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
