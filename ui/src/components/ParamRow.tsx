// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 单个参数的输入行：按算子声明的参数（ParamDef）生成开关、整数、小数、下拉框、路径、文字，显示单位和范围，
// 超出范围、填得不对或服务报错时标红。流程页的参数面板和运行画面的“调参数”侧栏共用这个组件。

import { type KeyboardEvent, useLayoutEffect, useRef, useState } from "react";
import type { OperatorInfo, ParamInfo } from "../api/types";
import {
    paramKind,
    type ParamState,
    paramState,
    paramText,
    parseParamText,
    rangeText,
} from "../flow/params";
import { isFontParam } from "../fonts";
import { modelTaskOf, thresholdParam } from "../models";
import { FontPicker, type TeachControl } from "./FontPicker";
import { ModelPicker } from "./ModelPicker";

type Json = Record<string, unknown>;

export interface DraftProps {
    onInvalidChange(delta: 1 | -1): void;
    onPendingChange(delta: 1 | -1): void;
}

// 跟踪输入框里的未提交草稿（不管合不合法）和不可解析的非法草稿，改好、按 Esc 或换节点时清除。
export function useDraftFlag(active: boolean, report: (delta: 1 | -1) => void) {
    useLayoutEffect(() => {
        if (!active) return;
        report(1);
        return () => report(-1);
    }, [active, report]);
}

export interface ParamRowProps extends DraftProps {
    def: ParamInfo;
    nodeId: string;
    content: Json;
    editable: boolean;
    info: OperatorInfo;
    // 流程页用来选模型、字模；运行中调参数不传，不显示选择器。
    flowDir?: string;
    teach?: TeachControl;
    // 可选：用外部算好的状态代替直接从 content 读（运行中调参数只记改动项，不改整份内容）。
    overrideState?: ParamState;
    // 可选：这一项已被修改（标出改动）。
    modified?: boolean;
    // 可选：服务端针对这一项返回的错误原文（标红并在下面显示原文）。
    serverError?: string | null;
    // 可选：输入框里填合法值时立刻回调 onSet（运行中调参数用，方便直接点“应用”）；打到一半不合法，或者按
    // Esc，就回到开始打字以前的值。流程页保持 false（回车或离开输入框再写进撤销历史）。
    liveCommit?: boolean;
    onSet(name: string, value: unknown): void;
    onReset(name: string): void;
}

export function ParamRow({
    def,
    nodeId,
    content,
    info,
    flowDir,
    teach,
    editable,
    overrideState,
    modified = false,
    serverError = null,
    liveCommit = false,
    onSet,
    onReset,
    onInvalidChange,
    onPendingChange,
}: ParamRowProps) {
    const kind = paramKind(def);
    const state = overrideState ?? paramState(content, nodeId, def);
    // 输入框里还没写进流程的文字，和它的问题（不是数字之类）。
    const [draft, setDraft] = useState<string | null>(null);
    const [error, setError] = useState<string | null>(null);
    // liveCommit 时，开始打字以前的值。
    const beforeRef = useRef(state);
    const problem = error ?? state.problem;
    const hasServerError = serverError !== null && serverError !== "";
    const hasProblem = problem !== null || hasServerError;
    const range = rangeText(def);
    const id = `param-${nodeId}-${def.name}`;
    useDraftFlag(draft !== null, onPendingChange);
    useDraftFlag(draft !== null && !parseParamText(def, draft).ok, onInvalidChange);

    function commit() {
        if (draft === null) return;
        const parsed = parseParamText(def, draft);
        if (!parsed.ok) {
            setError(parsed.error);
            return;
        }
        setDraft(null);
        setError(null);
        if (!Object.is(parsed.value, state.value)) onSet(def.name, parsed.value);
    }

    // 不要已经写进去的前半截（例如想填 12.08，填到 12.0 又打错了）。
    function restoreBefore() {
        const before = beforeRef.current;
        if (before.written) onSet(def.name, before.value);
        else onReset(def.name);
    }

    function onKeyDown(e: KeyboardEvent<HTMLInputElement>) {
        if (e.key === "Enter") commit();
        if (e.key === "Escape") {
            if (liveCommit && draft !== null) restoreBefore();
            setDraft(null);
            setError(null);
        }
    }

    let control;
    if (kind === "bool") {
        control = (
            <input
                id={id}
                type="checkbox"
                checked={state.value === true}
                disabled={!editable}
                onChange={(e) => onSet(def.name, e.target.checked)}
            />
        );
    } else if (kind === "choice") {
        const value = paramText(state.value);
        const known = def.choices.some((c) => c.value === state.value);
        control = (
            <select
                id={id}
                value={value}
                disabled={!editable}
                aria-invalid={hasProblem}
                onChange={(e) => onSet(def.name, e.target.value)}
            >
                {!known && <option value={value}>{value}</option>}
                {def.choices.map((c) => (
                    <option key={c.value} value={c.value}>
                        {c.label || c.value}
                    </option>
                ))}
            </select>
        );
    } else if (kind === "unknown") {
        control = <code id={id}>{paramText(state.value)}</code>;
    } else {
        control = (
            <input
                id={id}
                type="text"
                value={draft ?? paramText(state.value)}
                disabled={!editable}
                placeholder={kind === "path" ? "相对流程文件所在的目录" : undefined}
                aria-invalid={hasProblem}
                onChange={(e) => {
                    const next = e.target.value;
                    if (draft === null) beforeRef.current = state;
                    setDraft(next);
                    if (liveCommit) {
                        const parsed = parseParamText(def, next);
                        if (parsed.ok) {
                            setError(null);
                            if (!Object.is(parsed.value, state.value))
                                onSet(def.name, parsed.value);
                        } else {
                            setError(parsed.error);
                            restoreBefore();
                        }
                    } else {
                        setError(null);
                    }
                }}
                onBlur={commit}
                onKeyDown={onKeyDown}
            />
        );
    }

    // 从库里选了文件：写了一半的路径不要了。
    function pick(path: string) {
        setDraft(null);
        setError(null);
        onSet(def.name, path);
    }

    let picker = null;
    if (flowDir !== undefined && teach !== undefined) {
        const modelTask = modelTaskOf(info.name, def);
        if (modelTask !== null) {
            const threshold = thresholdParam(info);
            picker = (
                <ModelPicker
                    task={modelTask}
                    dir={flowDir}
                    path={state.value}
                    editable={editable}
                    threshold={
                        threshold && {
                            def: threshold,
                            value: paramState(content, nodeId, threshold).value,
                        }
                    }
                    onSet={onSet}
                    onPick={pick}
                />
            );
        } else if (isFontParam(info.name, def)) {
            picker = (
                <FontPicker
                    dir={flowDir}
                    path={state.value}
                    editable={editable}
                    onPick={pick}
                    teach={teach}
                />
            );
        }
    }

    let note: string | null = null;
    if (problem !== null) note = problem;
    else if (kind === "unknown") note = `界面不认识这种参数（${def.type}），要在文件里改`;
    else if (range !== null) note = `范围 ${range}`;
    else if (kind === "path") note = "相对路径按流程文件所在的目录算";

    const rowClass = ["param-row", hasProblem ? "problem" : "", modified ? "modified" : ""]
        .filter(Boolean)
        .join(" ");

    return (
        <li className={rowClass} title={def.description} data-param={def.name}>
            <label htmlFor={id} className="param-label">
                {def.label || def.name}
            </label>
            {picker}
            <div className="param-input">
                {control}
                {def.unit !== "" && <span className="param-unit">{def.unit}</span>}
                <button
                    type="button"
                    className="param-reset"
                    disabled={!editable || !state.written}
                    title={`恢复默认值：${paramText(def.default)}`}
                    onClick={() => {
                        setDraft(null);
                        setError(null);
                        onReset(def.name);
                    }}
                >
                    默认
                </button>
            </div>
            {note !== null && <div className="param-note">{note}</div>}
            {hasServerError && (
                <code className="param-server-error" data-testid="param-server-error">
                    {serverError}
                </code>
            )}
        </li>
    );
}
