// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// detect_rf_detr 插件入口：注册 RF-DETR 系列算子。

#include "oi/plugin_api.h"
#include "rf_detr_common.h"

OI_PLUGIN_EXPORT int oi_plugin_abi_version() { return OI_PLUGIN_ABI_VERSION; }

OI_PLUGIN_EXPORT void oi_register_plugin(oi::Registry* registry, oi::Status* out_status) {
    const oi::OperatorFactory kFactories[] = {
        &oi_rf_detr::createDetectRfDetr,
        &oi_rf_detr::createSegmentRfDetr,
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
