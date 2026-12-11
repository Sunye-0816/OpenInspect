// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 参数面板：改流程时在画布右边，显示选中节点的参数，按算子声明的参数（ParamDef）生成：开关、整数、小数、
// 下拉框、路径（文本框，相对路径按流程文件所在的目录算）、文字。输入框后面是单位，下面是范围；超出范围、
// 类型不对时标红。每项能恢复默认值（从文件里删掉这一项）；advanced 的收在“更多参数”里；英文说明放在悬停
// 提示里。文字和数字改完（按回车或者离开输入框）才写进流程，开关、下拉框一改就写。

import { type KeyboardEvent, useState } from "react";
import type { OperatorInfo, ParamInfo } from "../api/types";
import type { NodeView } from "../flow/graph";
import {
    paramKind,
    paramState,
    paramText,
    parseParamText,
    rangeText,
    unknownParams,
} from "../flow/params";

type Json = Record<string, unknown>;

interface RowProps {
    def: ParamInfo;
    nodeId: string;
    content: Json;
    editable: boolean;
    onSet(name: string, value: unknown): void;
    onReset(name: string): void;
}

function ParamRow({ def, nodeId, content, editable, onSet, onReset }: RowProps) {
    const kind = paramKind(def);
    const state = paramState(content, nodeId, def);
    // 输入框里还没写进流程的文字，和它的问题（不是数字之类）。
    const [draft, setDraft] = useState<string | null>(null);
    const [error, setError] = useState<string | null>(null);
    const problem = error ?? state.problem;
    const range = rangeText(def);
    const id = `param-${nodeId}-${def.name}`;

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

    function onKeyDown(e: KeyboardEvent<HTMLInputElement>) {
        if (e.key === "Enter") commit();
        if (e.key === "Escape") {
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
                aria-invalid={problem !== null}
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
                aria-invalid={problem !== null}
                onChange={(e) => {
                    setDraft(e.target.value);
                    setError(null);
                }}
                onBlur={commit}
                onKeyDown={onKeyDown}
            />
        );
    }

    let note: string | null = null;
    if (problem !== null) note = problem;
    else if (kind === "unknown") note = `界面不认识这种参数（${def.type}），要在文件里改`;
    else if (range !== null) note = `范围 ${range}`;
    else if (kind === "path") note = "相对路径按流程文件所在的目录算";

    return (
        <li
            className={problem !== null ? "param-row problem" : "param-row"}
            title={def.description}
            data-param={def.name}
        >
            <label htmlFor={id} className="param-label">
                {def.label || def.name}
            </label>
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
        </li>
    );
}

interface Props {
    // 选中的节点：只选了一个时是它，没选、选了多个时为 null；count 是选了几个。
    node: NodeView | null;
    count: number;
    info: OperatorInfo | undefined;
    content: Json;
    editable: boolean;
    onSet(name: string, value: unknown): void;
    onReset(name: string): void;
}

export function ParamPanel(props: Props) {
    const { node, count, info, content, editable, onSet, onReset } = props;
    const advanced = info?.params.filter((p) => p.advanced) ?? [];
    // 收起的参数里有问题时先展开，免得看不见。
    const [more, setMore] = useState(
        () => node !== null && advanced.some((p) => paramState(content, node.id, p).problem),
    );

    let body;
    if (node === null) {
        body = (
            <p className="placeholder">
                {count > 1
                    ? `选了 ${count} 个节点，只选一个才能改参数。`
                    : "点一个节点，在这里看、改它的参数。"}
            </p>
        );
    } else if (node.kind === "input") {
        body = <p className="placeholder">流程输入对应工位的相机，没有参数。</p>;
    } else if (info === undefined) {
        body = <p className="placeholder">插件没加载，不知道有哪些参数。</p>;
    } else {
        const row = (def: ParamInfo) => (
            <ParamRow
                key={def.name}
                def={def}
                nodeId={node.id}
                content={content}
                editable={editable}
                onSet={onSet}
                onReset={onReset}
            />
        );
        const unknown = unknownParams(content, node.id, info);
        body = (
            <>
                {info.params.length === 0 && <p className="placeholder">这个算子没有参数。</p>}
                <ul className="param-list">{info.params.filter((p) => !p.advanced).map(row)}</ul>
                {advanced.length > 0 && (
                    <details
                        className="param-more"
                        open={more}
                        onToggle={(e) => setMore(e.currentTarget.open)}
                    >
                        <summary>更多参数（{advanced.length}）</summary>
                        <ul className="param-list">{advanced.map(row)}</ul>
                    </details>
                )}
                {unknown.length > 0 && (
                    <div className="param-unknown" role="alert" data-testid="param-unknown">
                        <p>
                            文件里有算子没有的参数：{unknown.join("、")}
                            。服务加载流程时会报错，删掉吧。
                        </p>
                        {unknown.map((name) => (
                            <button
                                key={name}
                                type="button"
                                disabled={!editable}
                                onClick={() => onReset(name)}
                            >
                                删掉 {name}
                            </button>
                        ))}
                    </div>
                )}
            </>
        );
    }

    return (
        <aside className="param-panel" aria-label="参数" data-testid="param-panel">
            {node !== null && (
                <header title={node.tooltip}>
                    <h3>{node.title}</h3>
                    <p className="param-node-id">{node.subtitle}</p>
                </header>
            )}
            {body}
        </aside>
    );
}
