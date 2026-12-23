// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 每 2 秒读一次对接状态（接口文档 3.16），给运行画面最上面一行和“对接”页用。

import { useEffect, useState } from "react";
import { api } from "./api/client";
import type { IntegrationState } from "./api/types";
import { integrationItems } from "./integration";

const POLL_MS = 2000;

// reloadKey 变了（重新连上服务、有人改了对接设置）马上再读。keepPolling 为 false 时，读到都没打开就不再读，
// 等 reloadKey 变。
export function useIntegration(reloadKey: number, keepPolling: boolean): IntegrationState | null {
    const [state, setState] = useState<IntegrationState | null>(null);
    useEffect(() => {
        let active = true;
        let timer: ReturnType<typeof setTimeout> | undefined;
        async function poll() {
            let again = true;
            if (document.visibilityState !== "hidden") {
                try {
                    const next = await api.integration();
                    if (!active) return;
                    setState(next);
                    again = keepPolling || integrationItems(next).length > 0;
                } catch {
                    // 连不上服务时整页有提示，这里留着上一次的，过一会儿再读。
                }
            }
            if (active && again) timer = setTimeout(() => void poll(), POLL_MS);
        }
        void poll();
        return () => {
            active = false;
            clearTimeout(timer);
        };
    }, [reloadKey, keepPolling]);
    return state;
}
