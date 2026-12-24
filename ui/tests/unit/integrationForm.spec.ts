// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// “对接”页的表单和 integration.json 互相换、保存前的检查。

import { expect, test } from "@playwright/test";
import {
    contentOf,
    EMPTY_FORM,
    formOf,
    formProblems,
    type IntegrationForm,
    keepsSaved,
    plcRegisters,
    sameForm,
    testContentOf,
    testProblems,
} from "../../src/integrationForm";

// 接口给的内容：请求头的值都是 null。
const FULL = {
    format: "openinspect.integration",
    version: 1,
    device: "AOI-01",
    opcua: {
        enabled: true,
        listen: "192.168.1.10",
        port: 4841,
        anonymous: "write",
        max_measurements: 64,
    },
    mes: {
        enabled: false,
        url: "http://192.168.1.50:8080/api?line=3",
        headers: { Authorization: null, "X-Line": null },
        timeout_ms: 3000,
        success: { pointer: "/result/code", equals: "0" },
    },
    plc: {
        enabled: true,
        host: "192.168.1.20",
        port: 1502,
        unit_id: 3,
        command_address: 100,
        status_address: 200,
        stations: ["side", "top"],
        poll_ms: 10,
        timeout_ms: 500,
    },
};

function mesForm(fields: Partial<IntegrationForm["mes"]>): IntegrationForm {
    const mes = { ...EMPTY_FORM.mes, enabled: true, url: "http://mes/api", ...fields };
    return { ...EMPTY_FORM, device: "AOI-01", mes };
}

test("读进来原样写回去，没改的口令写 null", () => {
    expect(contentOf(formOf(FULL))).toEqual(FULL);
    for (const equals of [0, 1.5, "ok", "", true, false, null]) {
        const content = { ...FULL, mes: { ...FULL.mes, success: { pointer: "/a", equals } } };
        expect(contentOf(formOf(content))).toEqual(content);
    }
});

test("没写的按服务的默认值，没写 enabled 算打开", () => {
    const form = formOf({ device: "A", opcua: {}, mes: { url: "http://mes/" } });
    expect(form.opcua).toEqual({ ...EMPTY_FORM.opcua, enabled: true });
    expect(form.mes).toEqual({ ...EMPTY_FORM.mes, enabled: true, url: "http://mes/" });
    expect(formOf({ device: "A" }).opcua.enabled).toBe(false);
    expect(formOf(null)).toEqual(EMPTY_FORM);
    expect(formOf({ device: "A", opcua: { listen: "0.0.0.0" } }).opcua.listen).toBe("all");
});

test("MES 什么都没填时不写进文件，填了一半就要填对", () => {
    const form = { ...EMPTY_FORM, device: " AOI-01 " };
    expect(formProblems(form)).toEqual({});
    expect(contentOf(form)).toEqual({
        format: "openinspect.integration",
        version: 1,
        device: "AOI-01",
        opcua: {
            enabled: false,
            listen: "127.0.0.1",
            port: 4840,
            anonymous: "read",
            max_measurements: 32,
        },
    });
    expect(Object.keys(formProblems(mesForm({ url: "", enabled: true })))).toEqual(["url"]);
    expect(Object.keys(formProblems(mesForm({ url: "mes", enabled: false })))).toEqual(["url"]);
});

test("PLC：没填的不写进文件，填了一半就要填对，两块寄存器不能重叠", () => {
    const plc = (fields: Partial<IntegrationForm["plc"]>): IntegrationForm => ({
        ...EMPTY_FORM,
        device: "A",
        plc: { ...EMPTY_FORM.plc, host: "10.0.0.2", stations: ["top"], ...fields },
    });
    const wrong = (fields: Partial<IntegrationForm["plc"]>) =>
        Object.keys(formProblems(plc(fields)));
    expect(contentOf(plc({ host: "", stations: [] }))).not.toHaveProperty("plc");
    expect(wrong({ host: "", stations: [] })).toEqual([]);
    expect(wrong({ host: "", stations: [], enabled: true })).toEqual(["plcHost", "plcStations"]);
    expect(wrong({})).toEqual([]);
    expect(formOf({ device: "A", plc: { host: "p", stations: ["top"] } }).plc).toEqual({
        ...EMPTY_FORM.plc,
        enabled: true,
        host: "p",
        stations: ["top"],
        commandAddress: "",
        statusAddress: "",
    });
    expect(wrong({ host: "192.168.1 .2" })).toEqual(["plcHost"]);
    expect(wrong({ port: "0" })).toEqual(["plcPort"]);
    expect(wrong({ unitId: "256" })).toEqual(["unitId"]);
    expect(wrong({ pollMs: "4", timeoutMs: "99" })).toEqual(["pollMs", "plcTimeoutMs"]);
    expect(wrong({ commandAddress: "", statusAddress: "x" })).toEqual([
        "commandAddress",
        "statusAddress",
    ]);
    // 两个工位：触发号占 2 个，状态占 9 个。
    const stations = ["top", "side"];
    expect(wrong({ stations, commandAddress: "8", statusAddress: "0" })).toEqual(["statusAddress"]);
    expect(wrong({ stations, commandAddress: "9", statusAddress: "0" })).toEqual([]);
    expect(wrong({ stations, commandAddress: "0", statusAddress: "1" })).toEqual(["statusAddress"]);
    expect(wrong({ stations, commandAddress: "0", statusAddress: "2" })).toEqual([]);
    expect(wrong({ stations, statusAddress: "65527" })).toEqual([]);
    expect(wrong({ stations, statusAddress: "65528" })).toEqual(["statusAddress"]);
    expect(wrong({ stations, commandAddress: "65535" })).toEqual(["commandAddress"]);
    expect(wrong({ stations: Array.from({ length: 31 }, (_, i) => `s${i}`) })).toEqual([
        "plcStations",
    ]);
    expect(plcRegisters(EMPTY_FORM.plc, 0)).toEqual({ command: 100, status: [201, 204] });
    expect(plcRegisters(EMPTY_FORM.plc, 1)).toEqual({ command: 101, status: [205, 208] });
    expect(plcRegisters({ ...EMPTY_FORM.plc, statusAddress: "" }, 0)).toBeNull();
});

test("加密：打开了才写进文件，MES 只认的证书跟着 https 的地址", () => {
    const pem = "-----BEGIN CERTIFICATE-----\nAA==\n-----END CERTIFICATE-----\n";
    const content = {
        ...FULL,
        opcua: { ...FULL.opcua, security: "required", trust_any_client: true },
        mes: { ...FULL.mes, url: "https://mes/api", certificate: pem },
    };
    const form = formOf(content);
    expect(contentOf(form)).toEqual(content);
    expect(testContentOf(form)).toMatchObject({ mes: { certificate: pem } });
    // 换回 http、不加密：这几项都不写。
    const plain = contentOf({
        ...form,
        opcua: { ...form.opcua, security: "none" },
        mes: { ...form.mes, url: FULL.mes.url },
    });
    expect(plain).toEqual(FULL);
    expect(formProblems(form)).toEqual({});
    expect(Object.keys(formProblems(form, false))).toEqual(["security", "url"]);
});

test("设备名、端口这些的范围", () => {
    const opcua = EMPTY_FORM.opcua;
    const wrong = (form: Partial<IntegrationForm>) =>
        Object.keys(formProblems({ ...EMPTY_FORM, device: "A", ...form }));
    expect(wrong({})).toEqual([]);
    for (const device of [" ", "一".repeat(43), "a\u0001b"]) {
        expect(wrong({ device })).toEqual(["device"]);
    }
    expect(wrong({ device: "一".repeat(42) })).toEqual([]);
    for (const port of ["", "0", "65536", "48.4", "-1", "1e3"]) {
        expect(wrong({ opcua: { ...opcua, port } })).toEqual(["port"]);
    }
    expect(wrong({ opcua: { ...opcua, port: "65535" } })).toEqual([]);
    expect(wrong({ opcua: { ...opcua, maxMeasurements: "1001" } })).toEqual(["maxMeasurements"]);
    expect(wrong({ opcua: { ...opcua, listen: "address" } })).toEqual(["address"]);
    expect(wrong({ opcua: { ...opcua, listen: "address", address: "10.0.0.2" } })).toEqual([]);
});

test("MES 地址", () => {
    const problem = (url: string) => formProblems(mesForm({ url })).url;
    for (const url of [
        "http://mes",
        "http://192.168.1.50:8080/api/inspection?line=3&x=%E4%B8%80",
        "http://[fe80::1]:80/",
        "http://mes?x=1",
    ]) {
        expect(problem(url)).toBeUndefined();
    }
    for (const url of ["https://mes/", "https://10.0.0.5:8443/api"]) {
        expect(problem(url)).toBeUndefined();
        // 不带加密的版本。
        expect(formProblems(mesForm({ url }), false).url).toContain("不带加密");
        expect(testProblems(mesForm({ url }), false).url).toContain("不带加密");
    }
    expect(problem("https://mes:x/")).toContain("https://主机");
    expect(problem("mes:80")).toContain("http://");
    expect(problem("http://mes/一")).toContain("%");
    expect(problem("http://mes/#a")).toContain("%");
    expect(problem("http://u:p@mes/")).toContain("Authorization");
    for (const url of [
        "http://",
        "http://mes:0/",
        "http://mes:65536",
        "http://m!s/",
        "http://a:",
    ]) {
        expect(problem(url)).toContain("主机");
    }
});

test("请求头：沿用存着的、换新的、改名、重名", () => {
    const saved = { name: "Authorization", value: "", saved: "Authorization" };
    const problems = (...headers: IntegrationForm["mes"]["headers"]) =>
        formProblems(mesForm({ headers }));
    expect(keepsSaved(saved)).toBe(true);
    expect(problems(saved, { name: "X-Line", value: " 3 ", saved: null })).toEqual({});
    expect(
        contentOf(mesForm({ headers: [saved, { name: "X-Line", value: " 3 ", saved: null }] })).mes,
    ).toMatchObject({ headers: { Authorization: null, "X-Line": "3" } });
    expect(problems({ ...saved, name: "X-Token" })).toEqual({
        "headers.0.value": "改了名字，值要重新填",
    });
    expect(problems({ ...saved, name: "X-Token", value: "x" })).toEqual({});
    expect(problems(saved, { name: "authorization", value: "x", saved: null })).toEqual({
        "headers.1.name": "和前面的重名",
    });
    expect(Object.keys(problems({ name: "", value: "", saved: null }))).toEqual([
        "headers.0.name",
        "headers.0.value",
    ]);
    for (const name of ["a b", "口令", "Host"]) {
        expect(Object.keys(problems({ name, value: "x", saved: null }))).toEqual([
            "headers.0.name",
        ]);
    }
});

test("应答正文里的值", () => {
    const wrong = (fields: Partial<IntegrationForm["mes"]>) =>
        Object.keys(formProblems(mesForm({ checkBody: true, equals: "0", ...fields })));
    expect(wrong({ pointer: "/result/code" })).toEqual([]);
    expect(wrong({ pointer: "/a~1b/c~0d" })).toEqual([]);
    for (const pointer of ["", "code", "/a~2"]) expect(wrong({ pointer })).toEqual(["pointer"]);
    expect(wrong({ pointer: "/a", equals: "" })).toEqual(["equals"]);
    expect(wrong({ pointer: "/a", equals: "ok" })).toEqual(["equals"]);
    expect(wrong({ pointer: "/a", equals: "", equalsType: "string" })).toEqual([]);
    expect(Object.keys(formProblems(mesForm({ pointer: "code" })))).toEqual([]);
});

test("测试消息只看设备名和 MES", () => {
    const form = {
        ...mesForm({ enabled: false }),
        opcua: { ...EMPTY_FORM.opcua, port: "x" },
    };
    expect(testProblems(form)).toEqual({});
    expect(Object.keys(testContentOf(form))).toEqual(["format", "version", "device", "mes"]);
    expect(Object.keys(testProblems(EMPTY_FORM))).toEqual(["device", "url"]);
});

test("改回原来的就不算改过", () => {
    const form = formOf(FULL);
    const changed = { ...form, device: "B" };
    expect(sameForm(form, changed)).toBe(false);
    expect(sameForm(form, { ...changed, device: "AOI-01" })).toBe(true);
});
