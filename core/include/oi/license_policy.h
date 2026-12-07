// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <string>

namespace oi {

// 插件的许可证闸门（与 third_party/license_policy.json 保持一致）。
// 允许：可以闭源商用分发的宽松许可证。
// 其余一律拒绝：AGPL、GPL、SSPL、仅限非商用、需付费、未知许可。
enum class LicenseDecision { kAllowed, kAllowedDynamicOnly, kDenied };

LicenseDecision evaluateLicense(const std::string& spdx_expression);

}  // namespace oi
