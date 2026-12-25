// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0

import { expect, test } from "@playwright/test";
import type { IntegrationState } from "../../src/api/types";
import { integrationItems } from "../../src/integration";

const OFF: IntegrationState = { config_error: null, opcua: null, mes: null, plc: null };
const MES: NonNullable<IntegrationState["mes"]> = {
    url: "http://mes/api",
    state: "idle",
    pending: 0,
    sent: 12,
    rejected: 0,
    last_sent_at: null,
    last_error: null,
};

// 一行的级别和说法。
function mes(fields: Partial<typeof MES>): string {
    const [item] = integrationItems({ ...OFF, mes: { ...MES, ...fields } });
    return `${item?.level} ${item?.text}`;
}

test("没打开的不出现，配置写错时说清楚", () => {
    expect(integrationItems(OFF)).toEqual([]);
    const items = integrationItems({
        ...OFF,
        config_error: "integration.json: 'device' is missing",
    });
    expect(items).toHaveLength(1);
    expect(items[0]).toMatchObject({
        level: "error",
        detail: "integration.json: 'device' is missing",
    });
});

test("OPC UA：连着几个客户端，没启动起来时给原因", () => {
    const opcua: IntegrationState["opcua"] = {
        endpoint: "opc.tcp://0.0.0.0:4840",
        sessions: 2,
        error: null,
        security: "optional",
        rejected_clients: 0,
    };
    expect(integrationItems({ ...OFF, opcua })).toEqual([
        {
            key: "opcua",
            level: "ok",
            text: "OPC UA 正常，连着 2 个客户端",
            detail: "opc.tcp://0.0.0.0:4840",
        },
    ]);
    expect(
        integrationItems({ ...OFF, opcua: { ...opcua, error: "port in use" } })[0],
    ).toMatchObject({
        level: "error",
        detail: "port in use",
    });
    expect(integrationItems({ ...OFF, opcua: { ...opcua, rejected_clients: 1 } })[0]?.text).toBe(
        "OPC UA 正常，连着 2 个客户端，1 个没被信任",
    );
});

test("PLC：连着、正在连、连不上", () => {
    const plc = { address: "10.0.0.2:502", connected: true, error: null, stations: [] };
    const item = (fields: Partial<NonNullable<IntegrationState["plc"]>>) =>
        integrationItems({ ...OFF, plc: { ...plc, ...fields } })[0];
    expect(item({})).toMatchObject({ key: "plc", level: "ok", detail: "10.0.0.2:502" });
    expect(item({ connected: false })).toMatchObject({ level: "warn", text: "正在连接 PLC" });
    expect(item({ connected: false, error: "timeout" })).toMatchObject({
        level: "error",
        text: "PLC 连不上，正在重试",
        detail: "timeout",
    });
});

test("MES：正在发的几条不算积压，拒收和重试都提醒", () => {
    const last_error = { time: "2026-12-23T10:00:00+08:00", record: 7, message: "HTTP 503" };
    expect(mes({})).toBe("ok MES 正常");
    expect(mes({ state: "sending", pending: 3, last_error })).toBe("ok MES 正常");
    expect(mes({ state: "sending", pending: 40 })).toBe("warn MES 正常，积压 40 条");
    expect(mes({ rejected: 2 })).toBe("warn MES 正常，拒收 2 条");
    expect(mes({ state: "retrying", pending: 1 })).toBe("error MES 发不出去，正在重试，积压 1 条");
    expect(mes({ state: "unavailable" })).toBe("error MES 发不了：运行记录库打不开");
    const [item] = integrationItems({ ...OFF, mes: { ...MES, state: "retrying", last_error } });
    expect(item?.detail).toBe("记录 #7：HTTP 503");
});
