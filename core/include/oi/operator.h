// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// Operator interface. This file is a CONTRACT (see AGENTS.md section 3).
#pragma once

#include <map>
#include <memory>
#include <string>
#include <variant>
#include <vector>

#include "oi/context.h"
#include "oi/status.h"

namespace oi {

using ParamValue = std::variant<bool, std::int64_t, double, std::string>;
using Params = std::map<std::string, ParamValue>;

struct ParamDef {
    std::string name;
    std::string description;
    ParamValue default_value;
    double min = 0.0;  // numeric params only; min == max means unbounded
    double max = 0.0;
};

struct PortDef {
    std::string name;
    std::string type;  // one of the Value alternatives, e.g. "Image", "Pose2D"
};

struct OperatorInfo {
    std::string name;     // unique, e.g. "locate.shape_match"
    std::string version;  // semver of the plugin
    std::string license;  // SPDX id of the plugin AND everything it links/loads, e.g. "Apache-2.0"
    std::string summary;
    std::vector<PortDef> inputs;
    std::vector<PortDef> outputs;
    std::vector<ParamDef> params;
};

// One processing step. An instance is NOT thread-safe; each pipeline thread owns its instances.
class IOperator {
public:
    virtual ~IOperator() = default;
    virtual OperatorInfo info() const = 0;
    // Load models, build templates. Called once before run().
    virtual Status init(const Params& params) = 0;
    // Read inputs from ctx under input_keys, write outputs under output_keys (same order as
    // info()).
    virtual Status run(Context& ctx, const std::vector<std::string>& input_keys,
                       const std::vector<std::string>& output_keys) = 0;
};

using OperatorFactory = std::unique_ptr<IOperator> (*)();

}  // namespace oi
