// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 运行画面最上面一行：OPC UA 和 MES 对接的状态，网页加密出了问题或者证书快过期时也写。都没有时整行不显示。

import { httpsItem } from "../https";
import { integrationItems } from "../integration";
import { useHttps } from "../useHttps";
import { useIntegration } from "../useIntegration";

const HTTPS_POLL_MS = 60_000; // 证书过期是按天算的

export function IntegrationBar({ reloadKey }: { reloadKey: number }) {
    const state = useIntegration(reloadKey, false);
    const { state: https } = useHttps(reloadKey, HTTPS_POLL_MS);
    const items = state === null ? [] : integrationItems(state);
    const encryption = https === null ? null : httpsItem(https, Date.now());
    if (encryption !== null && encryption.level !== "ok") items.push(encryption);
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
