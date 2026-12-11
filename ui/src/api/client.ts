// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// HTTP 接口（docs/api/service-api.md 第 2、3 节）和登录令牌。
//
// 令牌放在 sessionStorage：刷新页面不用重新登录；每个标签页各是一次登录（接口文档：锁属于一次登录），
// 关掉标签页就没了。服务说令牌过期或不认识时清掉令牌，通知 onTokenRejected 的监听者。

import { ApiError, isTokenRejected, toApiError } from "./errors";
import type {
    FlowFileInfo,
    FlowSaved,
    LockInfo,
    LoginResult,
    Me,
    Registry,
    RunState,
    ServiceInfo,
    StationFileInfo,
} from "./types";

const API_ROOT = "/api/v1";
const TOKEN_KEY = "openinspect.token";

function readStoredToken(): string | null {
    try {
        return sessionStorage.getItem(TOKEN_KEY);
    } catch {
        return null;
    }
}

let token: string | null = readStoredToken();
const tokenListeners = new Set<() => void>();
const rejectListeners = new Set<(e: ApiError) => void>();

export function getToken(): string | null {
    return token;
}

export function setToken(value: string | null): void {
    if (value === token) return;
    token = value;
    try {
        if (value === null) sessionStorage.removeItem(TOKEN_KEY);
        else sessionStorage.setItem(TOKEN_KEY, value);
    } catch {
        // 存不了（比如浏览器禁用了存储）就只在这个页面里有效。
    }
    for (const listener of tokenListeners) listener();
}

// 给 React 的 useSyncExternalStore 用。
export function subscribeToken(listener: () => void): () => void {
    tokenListeners.add(listener);
    return () => tokenListeners.delete(listener);
}

export function onTokenRejected(listener: (e: ApiError) => void): () => void {
    rejectListeners.add(listener);
    return () => rejectListeners.delete(listener);
}

async function request<T>(
    method: "GET" | "POST" | "PUT" | "DELETE",
    path: string,
    body?: unknown,
    extraHeaders: Record<string, string> = {},
): Promise<T> {
    const headers: Record<string, string> = { Accept: "application/json", ...extraHeaders };
    if (body !== undefined) headers["Content-Type"] = "application/json";
    const sent = token;
    if (sent !== null) headers.Authorization = `Bearer ${sent}`;
    let res: Response;
    try {
        res = await fetch(API_ROOT + path, {
            method,
            headers,
            body: body === undefined ? null : JSON.stringify(body),
            cache: "no-store",
        });
    } catch {
        throw new ApiError(0, "Unavailable", "", "cannot reach the service");
    }
    const text = await res.text().catch(() => "");
    let json: unknown = null;
    if (text !== "") {
        try {
            json = JSON.parse(text);
        } catch {
            json = null;
        }
    }
    if (!res.ok) {
        const error = toApiError(res.status, json, res.headers.get("Retry-After"));
        // 只处理这次请求带的令牌：期间已经换了令牌（重新登录过）时不动新的。
        if (sent !== null && sent === token && isTokenRejected(error)) {
            setToken(null);
            for (const listener of rejectListeners) listener(error);
        }
        throw error;
    }
    return json as T;
}

export const api = {
    info: () => request<ServiceInfo>("GET", "/info"),
    me: () => request<Me>("GET", "/auth/me"),
    registry: () => request<Registry>("GET", "/registry"),
    run: () => request<RunState>("GET", "/run"),
    stationFile: () => request<StationFileInfo>("GET", "/station-file"),
    // 流程文件不在时是 404 file_not_found，ApiError 的 body 里有 path 和 shared_with。
    flow: (station: string) =>
        request<FlowFileInfo>("GET", `/stations/${encodeURIComponent(station)}/flow`),

    // 3.7：锁定和续期一样，每 30 秒续一次；别人锁着时是 409 locked，ApiError 的 body 里有 lock。
    // 解锁时本来没锁也算成功。要 engineer。
    lockFlow: (station: string) =>
        request<{ lock: LockInfo }>("POST", `/stations/${encodeURIComponent(station)}/flow/lock`),
    unlockFlow: (station: string) =>
        request<null>("DELETE", `/stations/${encodeURIComponent(station)}/flow/lock`),

    // 3.5：替换流程，要先锁定。If-Match 带读到的版本：别人改过时 412 revision_mismatch；运行中 409 running；
    // 服务加载不了时多为 400，能对应到节点时 ApiError 的 body.error.node 是那个节点。要 engineer。
    saveFlow: (station: string, content: unknown, revision: string) =>
        request<FlowSaved>(
            "PUT",
            `/stations/${encodeURIComponent(station)}/flow`,
            { content },
            { "If-Match": `"${revision}"` },
        ),
    // 3.5：新建流程文件（文件不在时），要先锁定。If-None-Match: *：文件已经在了（别人刚建好）时 412 file_exists。
    // 别的出错同 saveFlow。要 engineer。
    createFlow: (station: string, content: unknown) =>
        request<FlowSaved>(
            "PUT",
            `/stations/${encodeURIComponent(station)}/flow`,
            { content },
            { "If-None-Match": "*" },
        ),

    // 3.6：开始、停止都等服务做完才返回（带模型的流程开始要几秒到几十秒），返回运行状态。要 engineer。
    startRun: () => request<RunState>("POST", "/run/start"),
    stopRun: () => request<RunState>("POST", "/run/stop"),

    async login(user: string, password: string): Promise<LoginResult> {
        const result = await request<LoginResult>("POST", "/auth/login", { user, password });
        setToken(result.token);
        return result;
    },

    // 服务那边作废令牌、解开它持有的锁。连不上服务也在本地清掉。
    async logout(): Promise<void> {
        try {
            await request<null>("POST", "/auth/logout");
        } finally {
            setToken(null);
        }
    },
};
