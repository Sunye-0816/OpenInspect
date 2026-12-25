// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// measure_fit 插件入口：注册找线和找圆四个算子。

#include "fit_common.h"
#include "oi/plugin_api.h"

OI_PLUGIN_EXPORT int oi_plugin_abi_version() { return OI_PLUGIN_ABI_VERSION; }

OI_PLUGIN_EXPORT void oi_register_plugin(oi::Registry* registry, oi::Status* out_status) {
    const oi::OperatorFactory kFactories[] = {
        &oi_measure_fit::createFindLine,
        &oi_measure_fit::createFindLineFixtured,
        &oi_measure_fit::createFindCircle,
        &oi_measure_fit::createFindCircleFixtured,
    };
    for (const oi::OperatorFactory& factory : kFactories) {
        const oi::Status st = registry->add(factory);
        if (!st.ok()) {
            *out_status = st;
            return;
        }
    }
    *out_status = oi::Status::Ok();
}
