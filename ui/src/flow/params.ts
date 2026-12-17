// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 参数面板用的纯函数：参数现在的值（文件里写了用文件的，没写用默认值）、值有什么问题（类型、可选值、范围，
// 规则同服务加载流程 core/src/flow.cpp 的 convertParam）、输入框里的文字怎么变成参数值。

import type { OperatorInfo, ParamInfo } from "../api/types";

type Json = Record<string, unknown>;

function isRecord(v: unknown): v is Json {
    return typeof v === "object" && v !== null && !Array.isArray(v);
}

// 参数用什么输入：开关、整数、小数、下拉框、路径、文字；unknown 是界面不认识的类型，只能在文件里改。
export type ParamKind = "bool" | "int" | "double" | "choice" | "path" | "text" | "unknown";

export function paramKind(def: ParamInfo): ParamKind {
    if (def.type === "bool") return "bool";
    if (def.type === "std::int64_t") return "int";
    if (def.type === "double") return "double";
    if (def.type !== "std::string") return "unknown";
    if (def.choices.length > 0) return "choice";
    // 名字以 _path 结尾的是路径，相对路径按流程文件所在的目录算。
    return def.name.endsWith("_path") ? "path" : "text";
}

// 节点文件里的 params（没写或者不是对象时为空）。
export function writtenParams(content: Json, nodeId: string): Json {
    const nodes = Array.isArray(content.nodes) ? content.nodes : [];
    const node = nodes.find((n): n is Json => isRecord(n) && n.id === nodeId);
    return node !== undefined && isRecord(node.params) ? node.params : {};
}

// 声明了范围（min < max）时的“最小 ~ 最大”，没有时为 null。
export function rangeText(def: ParamInfo): string | null {
    if (def.min === undefined || def.max === undefined || !(def.min < def.max)) return null;
    return `${def.min} ~ ${def.max}`;
}

// 值有什么问题，没问题时为 null。
export function paramProblem(def: ParamInfo, value: unknown): string | null {
    const kind = paramKind(def);
    if (kind === "unknown") return null;
    if (kind === "bool") return typeof value === "boolean" ? null : "要是开关（true 或 false）";
    if (kind === "choice" || kind === "path" || kind === "text") {
        if (typeof value !== "string") return "要是文字";
        if (kind === "choice" && !def.choices.some((c) => c.value === value)) {
            return `“${value}”不在可选值里`;
        }
        return null;
    }
    if (typeof value !== "number" || !Number.isFinite(value)) {
        return kind === "int" ? "要是整数" : "要是数字";
    }
    if (kind === "int" && !Number.isInteger(value)) return "要是整数";
    if (kind === "int" && !Number.isSafeInteger(value)) return "超过 2^53 的整数，浏览器读不准";
    const range = rangeText(def);
    if (range !== null && (value < (def.min as number) || value > (def.max as number))) {
        return `超出范围 ${range}`;
    }
    return null;
}

export interface ParamState {
    value: unknown;
    // 文件里写了这个参数（恢复默认值就是从文件里删掉）。
    written: boolean;
    problem: string | null;
}

export function paramState(content: Json, nodeId: string, def: ParamInfo): ParamState {
    const params = writtenParams(content, nodeId);
    const written = Object.hasOwn(params, def.name);
    const value = written ? params[def.name] : def.default;
    return { value, written, problem: paramProblem(def, value) };
}

// 文件里写了、算子却没有的参数：服务加载时会报错。
export function unknownParams(content: Json, nodeId: string, info: OperatorInfo): string[] {
    const known = new Set(info.params.map((p) => p.name));
    return Object.keys(writtenParams(content, nodeId)).filter((name) => !known.has(name));
}

// 输入框里显示的文字。
export function paramText(value: unknown): string {
    if (typeof value === "string") return value;
    if (typeof value === "number" || typeof value === "boolean") return String(value);
    return JSON.stringify(value) ?? "";
}

export type ParsedParam = { ok: true; value: unknown } | { ok: false; error: string };

// 输入框里的文字变成参数值（整数、小数、路径、文字）。超出范围的照样接受，由 paramProblem 标红。
export function parseParamText(def: ParamInfo, text: string): ParsedParam {
    const kind = paramKind(def);
    if (kind !== "int" && kind !== "double") return { ok: true, value: text };
    const trimmed = text.trim();
    if (kind === "int") {
        if (!/^[-+]?\d+$/.test(trimmed)) return { ok: false, error: "要填整数" };
        const value = Number(trimmed);
        if (!Number.isSafeInteger(value)) return { ok: false, error: "数太大了" };
        return { ok: true, value };
    }
    const value = Number(trimmed);
    if (trimmed === "" || !Number.isFinite(value)) return { ok: false, error: "要填数字" };
    return { ok: true, value };
}
