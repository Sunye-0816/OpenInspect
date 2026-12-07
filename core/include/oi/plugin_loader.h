// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <string>
#include <vector>

#include "oi/registry.h"

namespace oi {

// Loads plugin shared libraries (.dll / .dylib / .so) and calls their entry point.
// Libraries stay loaded for the lifetime of the process.
class PluginLoader {
public:
    Status load(const std::string& path, Registry& registry);
    // Loads every plugin in a directory; returns one Status per file that failed.
    std::vector<Status> loadDirectory(const std::string& dir, Registry& registry);
};

}  // namespace oi
