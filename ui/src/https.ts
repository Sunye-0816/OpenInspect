// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 网页加密（接口文档 3.29）的设置怎么检查、状态怎么说、从哪个地址打开。

import type { HttpAccess, HttpsSettings, HttpsState } from "./api/types";
import type { IntegrationItem } from "./integration";

// 端口存成文字：填到一半时不是数字。
export interface HttpsForm {
    enabled: boolean;
    port: string;
    http: HttpAccess;
}

// 页面现在的地址，window.location 里要用的几项。
export type PageAddress = Pick<Location, "protocol" | "hostname" | "port">;

const DAY_MS = 24 * 3600 * 1000;
// 离过期不到这么多天就提醒：找 IT 部门换一张要几天。
const EXPIRY_NOTICE_DAYS = 30;

export function httpsFormOf(state: HttpsState): HttpsForm {
    return { enabled: state.enabled, port: String(state.port), http: state.http };
}

export function settingsOf(form: HttpsForm): HttpsSettings {
    return { enabled: form.enabled, port: Number(form.port), http: form.http };
}

export function sameHttps(a: HttpsForm, b: HttpsForm): boolean {
    return a.enabled === b.enabled && a.port.trim() === b.port && a.http === b.http;
}

export function httpsPortProblem(port: string, page: PageAddress): string | null {
    const value = port.trim();
    if (!/^\d{1,5}$/.test(value) || Number(value) < 1 || Number(value) > 65535) {
        return "填 1 到 65535 的整数";
    }
    if (page.protocol === "http:" && Number(value) === Number(page.port || "80")) {
        return "不能和不加密的端口一样";
    }
    return null;
}

const isLoopback = (name: string) =>
    name === "localhost" || name === "::1" || name.startsWith("127.");

const addressOf = (host: string, port: number) =>
    `https://${host.includes(":") && !host.startsWith("[") ? `[${host}]` : host}:${port}/`;

// 证书上写着的、别的电脑能用的地址。
export function httpsAddresses(state: HttpsState): string[] {
    const names = state.certificate?.names ?? [];
    return names
        .filter((name) => !isLoopback(name) && !name.includes("*"))
        .map((name) => addressOf(name, state.port));
}

// 这台电脑现在的名字和地址里，软件自己生成的证书上没有的。导入的证书写什么由工厂定，不提醒。
export function missingNames(state: HttpsState): string[] {
    const { certificate } = state;
    if (certificate === null || certificate.source !== "generated") return [];
    const names = certificate.names.map((name) => name.toLowerCase());
    return state.suggested_names.filter((name) => !names.includes(name.toLowerCase()));
}

// 状态怎么说；没打开也没出错时为 null。
export function httpsItem(state: HttpsState, now: number): IntegrationItem | null {
    const item = { key: "https", detail: state.error ?? "" } as const;
    if (state.error !== null) return { ...item, level: "error", text: "网页加密没启动起来" };
    if (!state.enabled) return null;
    if (state.certificate !== null) {
        const days = Math.floor((Date.parse(state.certificate.not_after) - now) / DAY_MS);
        if (days < 0) return { ...item, level: "error", text: "网页加密的证书过期了，要换一张" };
        if (days < EXPIRY_NOTICE_DAYS) {
            return { ...item, level: "warn", text: `网页加密的证书还有 ${days} 天过期` };
        }
    }
    if (!state.running) return { ...item, level: "warn", text: "网页加密正在启动" };
    return { ...item, level: "ok", text: "网页加密正常" };
}

// 存了以后这个页面的地址还能不能用：要换到别的地址时返回它；"lost" 是要断开，又不知道换到哪。
export function addressAfter(
    settings: HttpsSettings,
    page: PageAddress,
    local: boolean,
): string | "lost" | null {
    const host = page.hostname;
    if (page.protocol === "https:") {
        if (!settings.enabled) return "lost";
        return Number(page.port || "443") === settings.port ? null : addressOf(host, settings.port);
    }
    return settings.enabled && settings.http === "redirect" && !local
        ? addressOf(host, settings.port)
        : null;
}
