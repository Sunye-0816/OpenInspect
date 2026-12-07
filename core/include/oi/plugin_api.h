// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// Plugin entry point. Every plugin shared library exports exactly these two C symbols.
// Plugins must be built with the same compiler and the same OpenInspect version as the host.
#pragma once

#include "oi/registry.h"

#if defined(_WIN32)
#define OI_PLUGIN_EXPORT extern "C" __declspec(dllexport)
#else
#define OI_PLUGIN_EXPORT extern "C" __attribute__((visibility("default")))
#endif

// Bump when types.h, operator.h, inference.h or registry.h change incompatibly.
#define OI_PLUGIN_ABI_VERSION 1

// Usage inside a plugin:
//   OI_PLUGIN_EXPORT int oi_plugin_abi_version() { return OI_PLUGIN_ABI_VERSION; }
//   OI_PLUGIN_EXPORT void oi_register_plugin(oi::Registry* r, oi::Status* s) { *s =
//   r->add(&create); }
using OiPluginAbiVersionFn = int (*)();
using OiRegisterPluginFn = void (*)(oi::Registry* registry, oi::Status* out_status);

#define OI_PLUGIN_ABI_SYMBOL "oi_plugin_abi_version"
#define OI_PLUGIN_REGISTER_SYMBOL "oi_register_plugin"
