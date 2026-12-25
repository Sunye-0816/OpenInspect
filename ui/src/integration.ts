// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 对接状态（接口文档 3.16）换成运行画面上的说法。没打开的不出现。

import type { IntegrationState } from "./api/types";

export interface IntegrationItem {
    key: "config" | "https" | "opcua" | "mes" | "plc";
    level: "ok" | "warn" | "error";
    text: string;
    detail: string; // 原因，鼠标停上去看；没有时为空字符串
}

// 每件都要发一次，积压几条是正常的，到这么多才说。
const BACKLOG = 10;

function mesItem(mes: NonNullable<IntegrationState["mes"]>): IntegrationItem {
    const last = mes.last_error;
    const reason = last === null ? "" : `记录 #${last.record}：${last.message}`;
    const rejected = mes.rejected > 0 ? `，拒收 ${mes.rejected} 条` : "";
    const item = { key: "mes", detail: reason } as const;
    switch (mes.state) {
        case "unavailable":
            return { ...item, level: "error", text: "MES 发不了：运行记录库打不开" };
        case "retrying":
            return {
                ...item,
                level: "error",
                text: `MES 发不出去，正在重试，积压 ${mes.pending} 条${rejected}`,
            };
        case "sending":
        case "idle": {
            const backlog = mes.pending >= BACKLOG ? `，积压 ${mes.pending} 条` : "";
            return {
                ...item,
                level: backlog + rejected === "" ? "ok" : "warn",
                text: `MES 正常${backlog}${rejected}`,
            };
        }
    }
}

export function integrationItems(state: IntegrationState): IntegrationItem[] {
    const items: IntegrationItem[] = [];
    if (state.config_error !== null) {
        items.push({
            key: "config",
            level: "error",
            text: "OPC UA、MES 和 PLC 触发都没打开：integration.json 有错",
            detail: state.config_error,
        });
    }
    if (state.opcua !== null) {
        const { error, sessions, rejected_clients: refused } = state.opcua;
        items.push({
            key: "opcua",
            level: error === null ? "ok" : "error",
            text:
                error === null
                    ? `OPC UA 正常，连着 ${sessions} 个客户端` +
                      (refused > 0 ? `，${refused} 个没被信任` : "")
                    : "OPC UA 没启动起来",
            detail: error ?? state.opcua.endpoint,
        });
    }
    if (state.mes !== null) items.push(mesItem(state.mes));
    if (state.plc !== null) {
        const { connected, error, address } = state.plc;
        items.push(
            connected
                ? { key: "plc", level: "ok", text: "PLC 已连接，等拍照信号", detail: address }
                : {
                      key: "plc",
                      level: error === null ? "warn" : "error",
                      text: error === null ? "正在连接 PLC" : "PLC 连不上，正在重试",
                      detail: error ?? address,
                  },
        );
    }
    return items;
}
