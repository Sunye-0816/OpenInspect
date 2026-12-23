// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 运行画面最上面一行：OPC UA 和 MES 对接的状态。都没打开时整行不显示。

import { useEffect, useState } from "react";
import { api } from "../api/client";
import type { IntegrationState } from "../api/types";
import { integrationItems } from "../integration";

const POLL_MS = 2000;

// 每 2 秒读一次。配置只在服务启动时读，所以读到都没打开就不再读，等重新连上服务（reloadKey 变了）再看。
function useIntegration(reloadKey: number): IntegrationState | null {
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
                    again = integrationItems(next).length > 0;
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
    }, [reloadKey]);
    return state;
}

export function IntegrationBar({ reloadKey }: { reloadKey: number }) {
    const state = useIntegration(reloadKey);
    const items = state === null ? [] : integrationItems(state);
    if (items.length === 0) return null;
    return (
        <ul className="integration" aria-label="对接状态" data-testid="integration">
            {items.map((item) => (
                <li
                    key={item.key}
                    className={`integration-${item.level}`}
                    data-testid={`integration-${item.key}`}
                    title={item.detail}
                >
                    {item.text}
                    {item.level === "error" && item.detail !== "" && `（${item.detail}）`}
                </li>
            ))}
        </ul>
    );
}
