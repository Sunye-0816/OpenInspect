// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// “Python 算子”：左边是脚本列表，右边是选中的那个的情况。管理员能新建、上传、改、删、装别的包，工程师能看脚本和日志。
// 改脚本时整页换成编辑框（ScriptEditor）。

import { useCallback, useRef, useState } from "react";
import { api } from "../api/client";
import { ApiError, describeError } from "../api/errors";
import type { PythonOperator, PythonState } from "../api/types";
import type { LibraryList } from "../libraryList";
import { sizeText } from "../models";
import { scriptProblemText, versionsText } from "../python";
import "../models.css";
import "../python.css";
import { timeText } from "../text";
import { ConfirmDialog } from "./ConfirmDialog";
import { LogText } from "./LogText";
import { ModalDialog } from "./ModalDialog";
import { NewScriptDialog, type ScriptFile } from "./NewScriptDialog";
import { PackagesDialog } from "./PackagesDialog";
import { type OpenedScript, ScriptEditor } from "./ScriptEditor";

const LOG_LINES = 500;

function errorText(e: unknown): string {
    if (!(e instanceof ApiError)) return "操作没成功";
    const usedBy = (e.body as { used_by?: string[] } | null)?.used_by ?? [];
    const who = usedBy.length === 0 ? "" : `工位 ${usedBy.join("、")} 的流程`;
    return who + describeError(e);
}

const badge = (script: PythonOperator) =>
    script.problem === null ? null : script.problem.code === "bad_script" ? "脚本有错" : "还没用上";

// 读传上来的文件：一般是 UTF-8，中文 Windows 上有的编辑器存成 GBK。
async function readScript(file: File): Promise<ScriptFile> {
    const bytes = await file.arrayBuffer();
    let source: string;
    try {
        source = new TextDecoder("utf-8", { fatal: true }).decode(bytes);
    } catch {
        source = new TextDecoder("gb18030").decode(bytes);
    }
    return { fileName: file.name, source: source.replace(/\r\n?/g, "\n") };
}

function ScriptLogDialog({ name, onClose }: { name: string; onClose(): void }) {
    const read = useCallback(() => api.pythonLog(name, LOG_LINES), [name]);
    return (
        <ModalDialog title={`${name} 的日志`} className="job-log" onCancel={onClose}>
            <LogText read={read} live />
            <div className="actions">
                <button type="button" onClick={onClose}>
                    关闭
                </button>
            </div>
        </ModalDialog>
    );
}

interface PanelProps {
    script: PythonOperator;
    canRead: boolean;
    canEdit: boolean;
    onOpen(script: OpenedScript): void;
    onDeleted(): void;
}

function ScriptPanel({ script, canRead, canEdit, onOpen, onDeleted }: PanelProps) {
    const [busy, setBusy] = useState(false);
    const [error, setError] = useState<string | null>(null);
    const [confirming, setConfirming] = useState(false);
    const [showLog, setShowLog] = useState(false);

    async function run(action: () => Promise<void>) {
        setBusy(true);
        setError(null);
        try {
            await action();
        } catch (e) {
            setError(errorText(e));
        } finally {
            setBusy(false);
        }
    }

    async function open() {
        const { operator, source } = await api.pythonOperator(script.name);
        if (source === null) {
            setError("文件不是 UTF-8 编码，这里打不开。用别的编辑器另存成 UTF-8，再上传。");
            return;
        }
        onOpen({
            name: script.name,
            source: source.replace(/\r\n?/g, "\n"),
            revision: operator.revision,
            // 在外面改过、还没用上的，不改也能存。
            saved: operator.problem?.code !== "not_loaded",
        });
    }

    const problem = scriptProblemText(script);
    const used = script.used_by.length > 0;
    return (
        <aside className="model-detail" aria-label="算子详情" data-testid="python-detail">
            <h3>{script.label || script.name}</h3>
            {problem !== null && <p className="error">{problem}</p>}
            {script.running_old.length > 0 && (
                <p className="script-note">
                    工位 {script.running_old.join("、")}{" "}
                    正在运行，用的还是改以前的脚本。停止再开始就用新的。
                </p>
            )}
            <dl className="facts">
                <dt>流程里叫</dt>
                <dd>{script.op}</dd>
                <dt>用在工位</dt>
                <dd>{used ? script.used_by.join("、") : "没有在用"}</dd>
                <dt>改过的时间</dt>
                <dd>{timeText(script.time)}</dd>
            </dl>
            {error !== null && (
                <p className="error" role="alert">
                    {error}
                </p>
            )}
            {canRead && (
                <div className="actions">
                    <button
                        type="button"
                        className={canEdit ? "primary" : undefined}
                        disabled={busy}
                        onClick={() => void run(open)}
                    >
                        {canEdit ? "编辑" : "看脚本"}
                    </button>
                    <button type="button" onClick={() => setShowLog(true)}>
                        看日志
                    </button>
                    {canEdit && (
                        <button
                            type="button"
                            className="danger"
                            disabled={busy || used}
                            title={used ? "还有流程在用，不能删" : undefined}
                            onClick={() => setConfirming(true)}
                        >
                            删除
                        </button>
                    )}
                </div>
            )}
            {showLog && <ScriptLogDialog name={script.name} onClose={() => setShowLog(false)} />}
            {confirming && (
                <ConfirmDialog
                    title={`删除 ${script.name}？`}
                    message="数据目录的 backups 里会留一份。"
                    confirmText="删除"
                    onCancel={() => setConfirming(false)}
                    onConfirm={() => {
                        setConfirming(false);
                        void run(async () => {
                            await api.deletePythonOperator(script.name);
                            onDeleted();
                        });
                    }}
                />
            )}
        </aside>
    );
}

function StateNote({ python }: { python: PythonState }) {
    if (python.state === "ready") return null;
    return (
        <p className="error" role="alert" data-testid="python-state">
            {python.state === "unavailable"
                ? "这台电脑没装 Python 算子，这些脚本在流程里用不了。重新运行安装程序，勾上“Python 算子”。"
                : `Python 的运行环境起不来，要重新装一次软件。（${python.error?.message ?? ""}）`}
        </p>
    );
}

interface Props {
    python: LibraryList<PythonState>;
    canEdit: boolean; // 工程师以上，能看脚本和日志
    isAdmin: boolean; // 能改
    initial: string | null; // 从流程页点过来时先选中哪一个
    onDirtyChange(dirty: boolean): void;
}

export function PythonView({ python, canEdit, isAdmin, initial, onDirtyChange }: Props) {
    const { items: state, error, reload } = python;
    const [selected, setSelected] = useState(initial);
    const [opened, setOpened] = useState<OpenedScript | null>(null);
    // 新建的对话框：null 是没开，file 是传上来的文件。
    const [creating, setCreating] = useState<{ file: ScriptFile | null } | null>(null);
    const [showPackages, setShowPackages] = useState(false);
    const picker = useRef<HTMLInputElement>(null);
    if (state === null) {
        return error === null ? (
            <p className="placeholder">正在读 Python 算子…</p>
        ) : (
            <p className="error" role="alert">
                {error}
            </p>
        );
    }

    const scripts = state.operators;
    const writable = isAdmin && state.state === "ready";
    const current = scripts.find((s) => s.name === selected);
    if (opened !== null) {
        return (
            <ScriptEditor
                key={opened.name}
                script={opened}
                readOnly={!writable}
                onDirtyChange={onDirtyChange}
                onClose={() => {
                    setSelected(opened.name);
                    setOpened(null);
                    reload();
                }}
            />
        );
    }
    return (
        <section className="models-view">
            <header>
                <h2>Python 算子</h2>
                <span className="python-versions">{versionsText(state)}</span>
                {writable && (
                    <>
                        <button type="button" onClick={() => setShowPackages(true)}>
                            装别的包
                        </button>
                        <button type="button" onClick={() => picker.current?.click()}>
                            上传 .py 文件
                        </button>
                        <input
                            ref={picker}
                            type="file"
                            accept=".py"
                            hidden
                            data-testid="python-file"
                            onChange={(e) => {
                                const file = e.target.files?.[0];
                                e.target.value = ""; // 同一个文件改过以后还能再选
                                if (file !== undefined) {
                                    void readScript(file).then((f) => setCreating({ file: f }));
                                }
                            }}
                        />
                        <button
                            type="button"
                            className="primary"
                            onClick={() => setCreating({ file: null })}
                        >
                            新建
                        </button>
                    </>
                )}
            </header>
            <StateNote python={state} />
            {error !== null && (
                <p className="error" role="alert">
                    {error}
                    <button type="button" onClick={reload}>
                        再读一次
                    </button>
                </p>
            )}
            {scripts.length === 0 ? (
                <p className="placeholder" data-testid="no-scripts">
                    还没有自己写的算子。
                    {isAdmin
                        ? "点“新建”，从模板改起，存好了就能在流程里用。"
                        : "管理员登录后能在这里新建。"}
                </p>
            ) : (
                <div className="models-body">
                    <div className="model-list">
                        <table data-testid="python-operators">
                            <thead>
                                <tr>
                                    <th>名字</th>
                                    <th>文件</th>
                                    <th>用在工位</th>
                                    <th>大小</th>
                                    <th>日期</th>
                                </tr>
                            </thead>
                            <tbody>
                                {scripts.map((s) => (
                                    <tr
                                        key={s.name}
                                        className={s.name === selected ? "selected" : undefined}
                                        onClick={() => setSelected(s.name)}
                                    >
                                        <td>
                                            <button
                                                type="button"
                                                className="model-name"
                                                aria-pressed={s.name === selected}
                                            >
                                                {s.label || s.name}
                                            </button>
                                            {s.problem !== null && (
                                                <span
                                                    className="model-broken"
                                                    title={scriptProblemText(s) ?? ""}
                                                >
                                                    {badge(s)}
                                                </span>
                                            )}
                                        </td>
                                        <td>{s.name}.py</td>
                                        <td>{s.used_by.join("、") || "—"}</td>
                                        <td>{sizeText(s.size_bytes)}</td>
                                        <td title={timeText(s.time)}>
                                            {timeText(s.time).slice(0, 10)}
                                        </td>
                                    </tr>
                                ))}
                            </tbody>
                        </table>
                    </div>
                    {current !== undefined ? (
                        <ScriptPanel
                            key={current.name}
                            script={current}
                            canRead={canEdit}
                            canEdit={writable}
                            onOpen={setOpened}
                            onDeleted={() => {
                                setSelected(null);
                                reload();
                            }}
                        />
                    ) : (
                        <p className="placeholder model-detail">点一个算子，在这里看它的情况。</p>
                    )}
                </div>
            )}
            {showPackages && (
                <PackagesDialog
                    python={state}
                    onChanged={reload}
                    onClose={() => setShowPackages(false)}
                />
            )}
            {creating !== null && (
                <NewScriptDialog
                    scripts={scripts}
                    file={creating.file}
                    onCancel={() => setCreating(null)}
                    onDone={(name, source, replaced) => {
                        setCreating(null);
                        setOpened({
                            name,
                            source,
                            revision: replaced?.revision ?? null,
                            saved: false,
                        });
                    }}
                />
            )}
        </section>
    );
}
