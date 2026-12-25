// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 网页加密：状态怎么说，端口的检查，存了以后页面要不要换地址；证书文件的两种存法。

import { expect, test } from "@playwright/test";
import type { HttpsState } from "../../src/api/types";
import { derOf, pemOf, readCertificateFile, samePem } from "../../src/certificates";
import {
    addressAfter,
    httpsAddresses,
    httpsItem,
    httpsPortProblem,
    missingNames,
} from "../../src/https";

const NOW = Date.parse("2026-12-25T00:00:00+08:00");

function state(fields: Partial<HttpsState> = {}, until = "2036-12-22T10:00:00+08:00"): HttpsState {
    return {
        supported: true,
        enabled: true,
        port: 8643,
        http: "allow",
        listen: "0.0.0.0",
        running: true,
        error: null,
        certificate: {
            source: "generated",
            subject: "CN=AOI-01",
            issuer: "CN=AOI-01",
            self_signed: true,
            names: ["AOI-01", "192.168.1.20", "fd00::1", "localhost", "127.0.0.1", "::1"],
            not_before: "2026-12-24T10:00:00+08:00",
            not_after: until,
            sha256: "ab",
            pem: "",
        },
        suggested_names: ["aoi-01", "192.168.1.20"],
        ...fields,
    };
}

test("状态：正常、正在启动、没起来、快过期、过期了", () => {
    expect(httpsItem(state({ enabled: false, running: false }), NOW)).toBeNull();
    expect(httpsItem(state(), NOW)).toMatchObject({ level: "ok", text: "网页加密正常" });
    expect(httpsItem(state({ running: false }), NOW)).toMatchObject({ level: "warn" });
    expect(httpsItem(state({ running: false, error: "in use" }), NOW)).toMatchObject({
        level: "error",
        detail: "in use",
    });
    // 设置文件坏了：没打开也要说。
    expect(httpsItem(state({ enabled: false, error: "bad file" }), NOW)?.level).toBe("error");
    expect(httpsItem(state({}, "2027-01-24T00:00:00+08:00"), NOW)?.level).toBe("ok");
    expect(httpsItem(state({}, "2027-01-23T00:00:00+08:00"), NOW)).toMatchObject({
        level: "warn",
        text: "网页加密的证书还有 29 天过期",
    });
    expect(httpsItem(state({}, "2026-12-24T23:59:00+08:00"), NOW)?.level).toBe("error");
});

test("别的电脑用的地址，证书上少了哪些名字", () => {
    expect(httpsAddresses(state())).toEqual([
        "https://AOI-01:8643/",
        "https://192.168.1.20:8643/",
        "https://[fd00::1]:8643/",
    ]);
    expect(httpsAddresses(state({ certificate: null }))).toEqual([]);
    expect(missingNames(state())).toEqual([]);
    const moved = state({ suggested_names: ["AOI-01", "192.168.1.21"] });
    expect(missingNames(moved)).toEqual(["192.168.1.21"]);
    const imported = { ...moved.certificate!, source: "imported" as const };
    expect(missingNames({ ...moved, certificate: imported })).toEqual([]);
});

test("端口的范围，不能和页面现在的 http 端口一样", () => {
    const page = { protocol: "http:", hostname: "aoi", port: "8640" };
    expect(httpsPortProblem("8643", page)).toBeNull();
    for (const port of ["", "0", "65536", "x", "8640"]) {
        expect(httpsPortProblem(port, page)).not.toBeNull();
    }
    expect(httpsPortProblem("80", { ...page, port: "" })).not.toBeNull();
    expect(httpsPortProblem("8643", { ...page, protocol: "https:", port: "8643" })).toBeNull();
});

test("存了以后页面换到哪个地址", () => {
    const http = { protocol: "http:", hostname: "192.168.1.20", port: "8640" };
    const https = { protocol: "https:", hostname: "aoi", port: "8643" };
    const on = { enabled: true, port: 8643, http: "allow" } as const;
    const only = { ...on, http: "redirect" } as const;
    expect(addressAfter(on, http, false)).toBeNull();
    expect(addressAfter(only, http, false)).toBe("https://192.168.1.20:8643/");
    expect(addressAfter(only, http, true)).toBeNull(); // 工控机自己照样能用
    expect(addressAfter({ ...only, enabled: false }, http, false)).toBeNull();
    expect(addressAfter(only, https, false)).toBeNull();
    expect(addressAfter({ ...on, port: 9443 }, https, false)).toBe("https://aoi:9443/");
    expect(addressAfter({ ...on, port: 443 }, { ...https, port: "" }, false)).toBeNull();
    expect(addressAfter({ ...on, enabled: false }, https, true)).toBe("lost");
});

test("证书文件：PEM 原样用，DER 换成 PEM，别的不收", async () => {
    const der = Uint8Array.from({ length: 200 }, (_, i) => (i === 0 ? 0x30 : i));
    const pem = pemOf(der);
    expect(pem.split("\n").every((line) => line.length <= 64)).toBe(true);
    expect(derOf(`说明\n${pem}${pemOf(new Uint8Array([0x30]))}`)).toEqual(der);
    expect(samePem(pem, pem.replaceAll("\n", "\r\n"))).toBe(true);
    expect(samePem(pem, pemOf(new Uint8Array([0x30])))).toBe(false);
    expect(await readCertificateFile(new File([der], "a.cer"))).toBe(pem);
    expect(await readCertificateFile(new File([pem], "a.crt"))).toBe(pem);
    await expect(readCertificateFile(new File(["hello"], "a.txt"))).rejects.toThrow("不是证书");
    const big = new File([new Uint8Array(2 * 1024 * 1024)], "a.crt");
    await expect(readCertificateFile(big)).rejects.toThrow("太大");
});
