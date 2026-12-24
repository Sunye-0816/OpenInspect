// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 参数面板：改流程时在画布右边，显示选中节点的 ID 和参数，参数按算子声明的参数（ParamDef）生成：开关、整数、
// 小数、下拉框、路径（文本框，相对路径按流程文件所在的目录算；模型、字模文件上面多一个从库里选的下拉框）、文字。输入框后面是单位，下面是范围；超出范围、
// 类型不对时标红。每项能恢复默认值（从文件里删掉这一项）；advanced 的收在“更多参数”里；英文说明放在悬停
// 提示里。流程里有文字输出（读码、读文字）时，还能选工件编号取自哪一个。文字、数字和节点 ID 改完（按回车或者离开输入框）才写进流程，Esc 放弃；开关、下拉框一改就写。

import { type KeyboardEvent, useLayoutEffect, useState } from "react";
import type { OperatorInfo, ParamInfo, TryNodeResult } from "../api/types";
import { nodeIdError } from "../flow/edit";
import type { NodeView } from "../flow/graph";
import {
    paramKind,
    paramState,
    paramText,
    parseParamText,
    rangeText,
    unknownParams,
} from "../flow/params";
import { isFontParam } from "../fonts";
import { modelTaskOf, thresholdParam } from "../models";
import { FontPicker, type TeachControl } from "./FontPicker";
import { ModelPicker } from "./ModelPicker";
import { TryOutputs } from "./TryOutputs";

type Json = Record<string, unknown>;

interface DraftProps {
    onInvalidChange(delta: 1 | -1): void;
    onPendingChange(delta: 1 | -1): void;
}

// 跟踪输入框里的未提交草稿（不管合不合法）和不可解析的非法草稿，改好、按 Esc 或换节点时清除。
function useDraftFlag(active: boolean, report: (delta: 1 | -1) => void) {
    useLayoutEffect(() => {
        if (!active) return;
        report(1);
        return () => report(-1);
    }, [active, report]);
}

interface RowProps extends DraftProps {
    def: ParamInfo;
    nodeId: string;
    content: Json;
    editable: boolean;
    info: OperatorInfo;
    flowDir: string;
    teach: TeachControl;
    onSet(name: string, value: unknown): void;
    onReset(name: string): void;
}

function ParamRow({
    def,
    nodeId,
    content,
    info,
    flowDir,
    teach,
    editable,
    onSet,
    onReset,
    onInvalidChange,
    onPendingChange,
}: RowProps) {
    const kind = paramKind(def);
    const state = paramState(content, nodeId, def);
    // 输入框里还没写进流程的文字，和它的问题（不是数字之类）。
    const [draft, setDraft] = useState<string | null>(null);
    const [error, setError] = useState<string | null>(null);
    const problem = error ?? state.problem;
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

    // 从库里选了文件：写了一半的路径不要了。
    function pick(path: string) {
        setDraft(null);
        setError(null);
        onSet(def.name, path);
    }

    const modelTask = modelTaskOf(info.name, def);
    let picker = null;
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
        </li>
    );
}

interface IdProps extends DraftProps {
    id: string;
    content: Json;
    editable: boolean;
    onRename(to: string): void;
}

// 节点 ID：规则同服务加载流程，不能用时标红、不改。改了以后连线、流程输出跟着改（edit.renameNode）。
function NodeIdField({
    id,
    content,
    editable,
    onRename,
    onInvalidChange,
    onPendingChange,
}: IdProps) {
    const [draft, setDraft] = useState<string | null>(null);
    const [error, setError] = useState<string | null>(null);

    const to = draft?.trim() ?? id;
    const problem = to === id ? null : nodeIdError(content, to, id);
    useDraftFlag(draft !== null, onPendingChange);
    useDraftFlag(problem !== null, onInvalidChange);

    function commit() {
        if (draft === null) return;
        if (problem !== null) {
            setError(problem);
            return;
        }
        setDraft(null);
        setError(null);
        if (to !== id) onRename(to);
    }

    function onKeyDown(e: KeyboardEvent<HTMLInputElement>) {
        if (e.key === "Enter") commit();
        if (e.key === "Escape") {
            setDraft(null);
            setError(null);
        }
    }

    return (
        <div className={error !== null ? "param-row param-id problem" : "param-row param-id"}>
            <label htmlFor="param-node-id" className="param-label">
                节点 ID
            </label>
            <div className="param-input">
                <input
                    id="param-node-id"
                    type="text"
                    value={draft ?? id}
                    disabled={!editable}
                    spellCheck={false}
                    autoComplete="off"
                    aria-invalid={error !== null}
                    onChange={(e) => {
                        setDraft(e.target.value);
                        setError(null);
                    }}
                    onBlur={commit}
                    onKeyDown={onKeyDown}
                />
            </div>
            <div className="param-note">
                {error ?? "改了以后连线、流程输出跟着改；运行结果里的名字也跟着变。"}
            </div>
        </div>
    );
}

interface PartIdProps {
    // 流程里的文字输出，和现在选的（<节点ID>.<端口名>，不从图上读时为 null）。
    options: readonly { key: string; label: string }[];
    from: string | null;
    editable: boolean;
    onChange(key: string | null): void;
}

// 工件编号取自哪个文字输出（流程的 part_id_from）。管的是整个流程，放在这里是因为选中读码、读文字的节点时
// 正好要用；没选节点时也显示。
function PartIdField({ options, from, editable, onChange }: PartIdProps) {
    const known = from === null || options.some((o) => o.key === from);
    return (
        <div
            className={known ? "param-row param-part-id" : "param-row param-part-id problem"}
            data-testid="part-id-from"
        >
            <label htmlFor="flow-part-id-from" className="param-label">
                工件编号取自
            </label>
            <div className="param-input">
                <select
                    id="flow-part-id-from"
                    value={from ?? ""}
                    disabled={!editable}
                    aria-invalid={!known}
                    onChange={(e) => onChange(e.target.value === "" ? null : e.target.value)}
                >
                    <option value="">不从图上读</option>
                    {!known && <option value={from}>{from}</option>}
                    {options.map((o) => (
                        <option key={o.key} value={o.key}>
                            {o.label}
                        </option>
                    ))}
                </select>
            </div>
            <div className="param-note">
                {known
                    ? "读到的第一行当这一件的工件编号，写进运行记录，也发给 MES 和 OPC UA。PLC 或上位机给了编号的件，用它们给的。"
                    : "流程里没有这个文字输出，重新选一个。"}
            </div>
        </div>
    );
}

interface Props extends DraftProps {
    // 选中的节点：只选了一个时是它，没选、选了多个时为 null；count 是选了几个。
    node: NodeView | null;
    count: number;
    info: OperatorInfo | undefined;
    content: Json;
    editable: boolean;
    // 流程文件所在的目录：从模型库选模型时写相对它的路径。
    flowDir: string;
    // “教字模…”按钮。
    teach: TeachControl;
    onSet(name: string, value: unknown): void;
    onReset(name: string): void;
    // 节点改名（新 ID 已经查过能用）。
    onRename(to: string): void;
    // 这个节点这次试跑的结果，写在参数下面；没试跑过时为 null。
    result?: TryNodeResult | null;
    partId: PartIdProps;
}

export function ParamPanel(props: Props) {
    const { node, count, info, content, editable, flowDir, onSet, onReset, onRename } = props;
    const { result = null, partId } = props;
    const showPartId =
        node === null
            ? count === 0 && (partId.options.length > 0 || partId.from !== null)
            : node.outputs.some((p) =>
                  partId.options.some((o) => o.key === `${node.id}.${p.name}`),
              );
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
                info={info}
                flowDir={flowDir}
                teach={props.teach}
                onSet={onSet}
                onReset={onReset}
                onInvalidChange={props.onInvalidChange}
                onPendingChange={props.onPendingChange}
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
                <header>
                    <h3 title={node.tooltip}>{node.title}</h3>
                    {node.kind === "input" && <p className="param-node-id">{node.subtitle}</p>}
                </header>
            )}
            {node !== null && node.kind === "operator" && (
                <NodeIdField
                    id={node.id}
                    content={content}
                    editable={editable}
                    onRename={onRename}
                    onInvalidChange={props.onInvalidChange}
                    onPendingChange={props.onPendingChange}
                />
            )}
            {body}
            {showPartId && <PartIdField {...partId} />}
            {node !== null && result !== null && <TryOutputs result={result} info={info} />}
        </aside>
    );
}
