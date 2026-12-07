// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <string>

namespace oi {

// License gate for plugins (mirrors third_party/license_policy.json).
// Allowed: permissive licenses that permit closed-source commercial redistribution.
// Everything else (AGPL, GPL, SSPL, non-commercial, paid, unknown) is rejected.
enum class LicenseDecision { kAllowed, kAllowedDynamicOnly, kDenied };

LicenseDecision evaluateLicense(const std::string& spdx_expression);

}  // namespace oi
