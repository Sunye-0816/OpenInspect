// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 运行中调参数的纯函数：按流程节点顺序挑出能改的参数、合成未应用的改动、生成摘要和“改回去”请求。

import type { FlowParamChange, OperatorInfo, ParamInfo } from "../api/types";
import { paramProblem, type ParamState, paramState, paramText } from "./params";

type Json = Record<string, unknown>;

function isRecord(v: unknown): v is Json {
    return typeof v === "object" && v !== null && !Array.isArray(v);
}

export function paramKey(nodeId: string, paramName: string): string {
    return `${nodeId}\0${paramName}`;
}

export function isLiveEditableParam(def: ParamInfo, op: OperatorInfo): boolean {
    return !op.side_effects && def.needs_stop !== true;
}

export interface LiveNodeGroup {
    nodeId: string;
    op: OperatorInfo;
    common: ParamInfo[];
    advanced: ParamInfo[];
}

export interface LiveFlowScan {
    groups: LiveNodeGroup[];
    hasUnknownOperators: boolean;
}

// 一条 config_changed（what 为 flow）；seq 是界面自己按收到的先后编的号。
export interface FlowConfigEvent {
    seq: number;
    stations: string[];
    revision: string | null;
    by: string | null;
}

// 磁盘上的流程文件现在是哪个版本：读到内容以后又收到别人改的推送时，以推送为准。readSeq 是开始读的时候
// 收到的最后一条推送的号。拿它和工位正在跑的版本比，才知道是文件被人改过，还是只有栏里这一份旧了。
export function diskRevision(
    station: string,
    read: { revision: string; seq: number },
    event: FlowConfigEvent | null,
): string {
    const newer =
        event !== null &&
        event.seq > read.seq &&
        event.revision !== null &&
        event.stations.includes(station);
    return newer ? event.revision! : read.revision;
}

// 按流程文件里的节点先后挑出有可改参数的节点；没有参数或全是 needs_stop 的节点不列。
export function scanLiveParams(
    content: unknown,
    operators: ReadonlyMap<string, OperatorInfo>,
): LiveFlowScan {
    if (!isRecord(content) || !Array.isArray(content.nodes)) {
        return { groups: [], hasUnknownOperators: false };
    }
    const groups: LiveNodeGroup[] = [];
    let hasUnknownOperators = false;
    for (const raw of content.nodes) {
        if (!isRecord(raw) || typeof raw.id !== "string" || typeof raw.op !== "string") continue;
        const op = operators.get(raw.op);
        if (op === undefined) {
            hasUnknownOperators = true;
            continue;
        }
        const editable = op.params.filter((def) => isLiveEditableParam(def, op));
        if (editable.length === 0) continue;
        groups.push({
            nodeId: raw.id,
            op,
            common: editable.filter((p) => !p.advanced),
            advanced: editable.filter((p) => p.advanced),
        });
    }
    return { groups, hasUnknownOperators };
}

// edits 里的值：null 表示恢复默认值（从流程文件里去掉这一项），其它值表示要写成这个值。
export function effectiveParamState(
    content: Json,
    nodeId: string,
    def: ParamInfo,
    edits: ReadonlyMap<string, unknown>,
): ParamState {
    const base = paramState(content, nodeId, def);
    const key = paramKey(nodeId, def.name);
    if (!edits.has(key)) return base;
    const edited = edits.get(key);
    if (edited === null) {
        return { value: def.default, written: false, problem: paramProblem(def, def.default) };
    }
    return { value: edited, written: true, problem: paramProblem(def, edited) };
}

// 记录一项改动；改回和流程文件原来一样的，就从 edits 里去掉。
export function withParamEdit(
    edits: ReadonlyMap<string, unknown>,
    content: Json,
    nodeId: string,
    def: ParamInfo,
    next: unknown,
): Map<string, unknown> {
    const out = new Map(edits);
    const key = paramKey(nodeId, def.name);
    const base = paramState(content, nodeId, def);
    if (next === null) {
        if (!base.written) out.delete(key);
        else out.set(key, null);
        return out;
    }
    const sameAsFile =
        (base.written && Object.is(base.value, next)) ||
        (!base.written && Object.is(def.default, next));
    if (sameAsFile) out.delete(key);
    else out.set(key, next);
    return out;
}

function displayValue(def: ParamInfo, value: unknown): string {
    if (def.type === "bool") return value === true ? "开" : "关";
    if (def.choices.length > 0) {
        const hit = def.choices.find((c) => c.value === value);
        if (hit !== undefined) return hit.label || hit.value;
    }
    return paramText(value);
}

export interface PendingChangeItem {
    nodeId: string;
    def: ParamInfo;
    label: string;
    oldText: string;
    newText: string;
    value: unknown; // 发给服务的 value（恢复默认时为 null）
    // 用来“改回去”的旧值：文件里原来没写时为 null。
    revertValue: unknown;
    problem: string | null;
}

// 按界面展示的顺序整理所有改动，用于底部摘要、构造 PUT 请求体和构造“改回去”请求体。
export function collectPendingChanges(
    content: Json,
    groups: readonly LiveNodeGroup[],
    edits: ReadonlyMap<string, unknown>,
): PendingChangeItem[] {
    const items: PendingChangeItem[] = [];
    for (const group of groups) {
        for (const def of [...group.common, ...group.advanced]) {
            const key = paramKey(group.nodeId, def.name);
            if (!edits.has(key)) continue;
            const base = paramState(content, group.nodeId, def);
            const value = edits.get(key);
            const effectiveVal = value === null ? def.default : value;
            items.push({
                nodeId: group.nodeId,
                def,
                label: def.label || def.name,
                oldText: displayValue(def, base.value),
                newText:
                    value === null
                        ? `${displayValue(def, def.default)}（默认）`
                        : displayValue(def, value),
                value,
                revertValue: base.written ? base.value : null,
                problem: paramProblem(def, effectiveVal),
            });
        }
    }
    return items;
}

export function toApiChanges(items: readonly PendingChangeItem[]): FlowParamChange[] {
    return items.map((i) => ({ node: i.nodeId, param: i.def.name, value: i.value }));
}

export function toRevertChanges(items: readonly PendingChangeItem[]): FlowParamChange[] {
    return items.map((i) => ({ node: i.nodeId, param: i.def.name, value: i.revertValue }));
}

// 本地把已应用的参数改动合并进当前流程内容，避免应用后立刻闪回旧值。
export function applyChangesToFlowContent(
    content: unknown,
    changes: readonly FlowParamChange[],
): unknown {
    if (!isRecord(content) || !Array.isArray(content.nodes)) return content;
    const byNode = new Map<string, FlowParamChange[]>();
    for (const c of changes) {
        const list = byNode.get(c.node) ?? [];
        list.push(c);
        byNode.set(c.node, list);
    }
    const nextNodes = content.nodes.map((raw) => {
        if (!isRecord(raw) || typeof raw.id !== "string") return raw;
        const list = byNode.get(raw.id);
        if (list === undefined) return raw;
        const nextParams: Json = isRecord(raw.params) ? { ...raw.params } : {};
        for (const c of list) {
            if (c.value === null) delete nextParams[c.param];
            else nextParams[c.param] = c.value;
        }
        return { ...raw, params: nextParams };
    });
    return { ...content, nodes: nextNodes };
}

// 网络异常后重新读完流程，去掉已经和磁盘一致的改动项，保留还没生效的项。
export function pruneMatchingEdits(
    edits: ReadonlyMap<string, unknown>,
    content: Json,
    groups: readonly LiveNodeGroup[],
): Map<string, unknown> {
    let next = new Map<string, unknown>();
    for (const group of groups) {
        for (const def of [...group.common, ...group.advanced]) {
            const key = paramKey(group.nodeId, def.name);
            if (!edits.has(key)) continue;
            next = withParamEdit(next, content, group.nodeId, def, edits.get(key));
        }
    }
    return next;
}
