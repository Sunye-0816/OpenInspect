// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 运行中改参数出错时给人看的中文说明（接口文档 3.30）。没应用的改动都留着。

import { ApiError, describeError } from "../api/errors";
import { nodeOfError } from "./saveErrors";

export interface LiveParamError {
    text: string;
    // 服务给的原文（英文），放在出错项或提示下面给懂的人看；没有时为 null。
    detail: string | null;
    // 对应到节点、参数时填出来，界面把那一项标红。
    node: string | null;
    param: string | null;
    // 连不上服务或超时，不知道有没有改成：需要重新读一遍流程确认，不自动重发。
    uncertain: boolean;
    // 需要重新锁上才能再应用。
    needsRelock: boolean;
    // 文件版本已变，建议重新读流程。
    needsReload: boolean;
}

export function paramOfError(e: ApiError): string | null {
    const body = e.body;
    if (typeof body !== "object" || body === null) return null;
    const error = (body as { error?: unknown }).error;
    if (typeof error !== "object" || error === null) return null;
    const param = (error as { param?: unknown }).param;
    return typeof param === "string" && param !== "" ? param : null;
}

export function lockUserOfError(e: ApiError): string | null {
    const body = e.body;
    if (typeof body !== "object" || body === null) return null;
    const lock = (body as { lock?: unknown }).lock;
    if (typeof lock !== "object" || lock === null) return null;
    const user = (lock as { user?: unknown }).user;
    return typeof user === "string" && user !== "" ? user : null;
}

export function lockedByText(user: string | null): string {
    return user !== null
        ? `${user} 正在改这个流程，等改完再来。`
        : "别人正在改这个流程，等改完再来。";
}

export const LOCK_LOST_TEXT = "锁过期了，或者被管理员解开了。重新锁上再应用。";
export const STALE_RUN_TEXT = "流程文件在开始运行以后改过，要停止再开始才能在这里改";

export function liveParamErrorOf(e: unknown): LiveParamError {
    const base = {
        detail: null as string | null,
        node: null as string | null,
        param: null as string | null,
        uncertain: false,
        needsRelock: false,
        needsReload: false,
    };
    if (
        !(e instanceof ApiError) ||
        e.status === 0 ||
        e.status === 504 ||
        e.code === "DeadlineExceeded"
    ) {
        return {
            ...base,
            text: "连不上服务或者请求超时，不知道有没有改成。已经重新读了一遍流程，确认现在的值再决定。",
            uncertain: true,
        };
    }
    const detail = e.message === "" ? null : e.message;
    const node = nodeOfError(e);
    const param = paramOfError(e);
    switch (e.reason) {
        case "stopping":
            return { ...base, text: "正在停止运行，停完再应用。" };
        case "locked":
            return { ...base, text: lockedByText(lockUserOfError(e)), needsRelock: true };
        case "lock_required":
        case "lock_lost":
            return { ...base, text: LOCK_LOST_TEXT, needsRelock: true };
        case "revision_mismatch":
            return { ...base, text: "别人改过这个流程，重新读一遍再改。", needsReload: true };
        case "needs_stop":
            return { ...base, text: "这个参数要先停止运行才能改。", node, param };
        case "operator_changed":
            return {
                ...base,
                text: "这个算子的脚本改过了，停止再开始运行才能在这里改它的参数。",
                node,
            };
        case "flow_file_changed":
            return {
                ...base,
                text: "流程文件在开始运行以后改过，停止再开始运行才能在这里改。",
            };
        case "file_not_found":
            return { ...base, text: "这个流程文件已经不在了，重新读一遍。", needsReload: true };
    }
    if (node !== null && param !== null) {
        return {
            ...base,
            text: `节点 ${node} 的参数 ${param} 有问题，没有应用。`,
            detail,
            node,
            param,
        };
    }
    if (node !== null) {
        return {
            ...base,
            text: `节点 ${node} 有问题，服务加载不了这个流程，没有应用。`,
            detail,
            node,
        };
    }
    if (e.status === 400) {
        return { ...base, text: "服务加载不了这个流程，没有应用。", detail };
    }
    return { ...base, text: `应用失败：${describeError(e)}。改动还留着。`, detail };
}
