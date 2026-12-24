// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 运行画面最上面一行：OPC UA 和 MES 对接的状态。都没打开时整行不显示。

import { integrationItems } from "../integration";
import { useIntegration } from "../useIntegration";

export function IntegrationBar({ reloadKey }: { reloadKey: number }) {
    const state = useIntegration(reloadKey, false);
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
