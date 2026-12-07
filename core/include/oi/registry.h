// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <map>
#include <memory>
#include <string>
#include <vector>

#include "oi/operator.h"

namespace oi {

// Holds every operator type known to the process. Plugins add to it from their entry point.
class Registry {
public:
    // Rejects duplicates and operators whose declared license fails the license policy.
    Status add(OperatorFactory factory);

    std::unique_ptr<IOperator> create(const std::string& name) const;
    std::vector<OperatorInfo> list() const;

private:
    struct Entry {
        OperatorInfo info;
        OperatorFactory factory;
    };
    std::map<std::string, Entry> entries_;
};

}  // namespace oi
