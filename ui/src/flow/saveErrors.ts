// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 保存流程出错时给人看的说明（接口文档 3.5：先查运行中、锁、版本，再加载一遍流程、对相机）。改动都还留着。

import { ApiError, describeError } from "../api/errors";

export interface SaveError {
    text: string;
    // 服务给的原文（英文），放在下面给懂的人看；没有时为 null。
    detail: string | null;
    // 服务加载流程时出错的节点（error.node），界面把它标红、选中；对应不到节点时为 null。
    node: string | null;
}

// 加载出错时 error 里的 node。
export function nodeOfError(e: ApiError): string | null {
    const body = e.body;
    if (typeof body !== "object" || body === null) return null;
    const error = (body as { error?: unknown }).error;
    if (typeof error !== "object" || error === null) return null;
    const node = (error as { node?: unknown }).node;
    return typeof node === "string" && node !== "" ? node : null;
}

// 流程文件不在（404 file_not_found）时，正文在 error 之外带的 path 和 shared_with。
export interface MissingFlowMeta {
    path: string;
    shared_with: string[];
}

export function missingFlowMeta(e: unknown): MissingFlowMeta | null {
    if (!(e instanceof ApiError) || e.reason !== "file_not_found") return null;
    const body = e.body;
    if (typeof body !== "object" || body === null) return null;
    const { path, shared_with } = body as { path?: unknown; shared_with?: unknown };
    if (typeof path !== "string") return null;
    const shared = Array.isArray(shared_with)
        ? shared_with.filter((s): s is string => typeof s === "string")
        : [];
    return { path, shared_with: shared };
}

// 保存遇到版本对不上、文件刚建好、文件已经不在了（412 或 file_not_found）：放弃改动后必须先重读新版本才能再编辑。
export function saveNeedsReload(e: unknown): boolean {
    if (!(e instanceof ApiError)) return false;
    return (
        e.status === 412 ||
        e.reason === "revision_mismatch" ||
        e.reason === "file_exists" ||
        e.reason === "file_not_found"
    );
}

export function saveErrorOf(e: unknown): SaveError {
    if (!(e instanceof ApiError))
        return { text: `保存出错：${String(e)}`, detail: null, node: null };
    const detail = e.message === "" ? null : e.message;
    switch (e.reason) {
        case "running":
            return {
                text: "正在运行，不能保存。先停止运行再保存，改动还留着。",
                detail: null,
                node: null,
            };
        case "lock_required":
            return {
                text: "这个流程已经不在你手里（锁过期了，或者被管理员解开了），没有保存。重新锁上再保存。",
                detail: null,
                node: null,
            };
        case "locked":
            return {
                text: "别人锁上了这个流程，没有保存。等别人改完，重新锁上再保存。",
                detail: null,
                node: null,
            };
        case "revision_mismatch":
            return {
                text:
                    "别人改过这个流程（和你开始改时读到的不一样），没有保存，免得覆盖别人的改动。" +
                    "点“完成”丢掉改动，重新读一遍再改。",
                detail: null,
                node: null,
            };
        case "file_exists":
            return {
                text: "别人刚建好了这个流程文件，没有保存，免得覆盖别人的。点“完成”丢掉改动，重新读一遍再改。",
                detail: null,
                node: null,
            };
        case "file_not_found":
            return {
                text: "这个流程文件已经不在了，没有保存。点“完成”丢掉改动，重新读一遍再改。",
                detail: null,
                node: null,
            };
        case "inputs_mismatch":
            return {
                text:
                    "流程的输入和工位的相机对不上，没有保存：每台相机对应流程的一个输入（名字是工位文件里" +
                    "相机的 input，默认 image），类型要是 Image。",
                detail,
                node: null,
            };
    }
    const node = nodeOfError(e);
    if (node !== null) {
        return { text: `节点 ${node} 有问题，服务加载不了这个流程，没有保存。`, detail, node };
    }
    if (e.status === 400) return { text: "服务加载不了这个流程，没有保存。", detail, node: null };
    return { text: `保存出错：${describeError(e)}。改动还留着。`, detail, node: null };
}
