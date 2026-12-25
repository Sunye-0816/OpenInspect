// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 写一个 Python 算子的脚本。存的时候服务先检查，有错就不存，跳到出错的那一行；存好了接着在这里改。
// 工程师、运行环境用不了时只能看。

import { useEffect, useRef, useState } from "react";
import { api } from "../api/client";
import { ApiError, describeError } from "../api/errors";
import type { PythonSaved } from "../api/types";
import { MAX_SCRIPT_BYTES, scriptErrorOf, type ScriptError } from "../python";
import { saveBlob } from "../saveBlob";
import { CodeArea } from "./CodeArea";
import { ConfirmDialog } from "./ConfirmDialog";

export interface OpenedScript {
    name: string;
    source: string;
    revision: string | null; // 要换掉的那一版，null 是新建
    saved: boolean; // source 就是服务上存着、用着的
}

interface Props {
    script: OpenedScript;
    readOnly: boolean;
    onDirtyChange(dirty: boolean): void;
    onClose(): void;
}

function failureText(e: unknown): string {
    if (!(e instanceof ApiError)) return `没存成：${String(e)}`;
    if (e.reason === "revision_mismatch" || e.reason === "operator_not_found") {
        const what = e.reason === "revision_mismatch" ? "别人刚改过" : "别人刚删了";
        return `${what}这个脚本，你的改动存不进去。先点“下载”留着你这份，再回列表重新打开。`;
    }
    return `没存成：${describeError(e)}`;
}

// 存好以后要提醒的。
function savedNotes({ operator, interface_changed }: PythonSaved): string[] {
    const notes = [];
    if (interface_changed && operator.used_by.length > 0) {
        notes.push(
            `端口或者参数和原来的不一样了，工位 ${operator.used_by.join("、")} 的流程要打开看一眼还对不对。`,
        );
    }
    if (operator.running_old.length > 0) {
        notes.push(
            `工位 ${operator.running_old.join("、")} 正在运行，停止再开始才用新的；试跑马上用新的。`,
        );
    }
    return notes;
}

export function ScriptEditor({ script, readOnly, onDirtyChange, onClose }: Props) {
    const [text, setText] = useState(script.source);
    // 服务上存着、用着的那一份；新的、传上来的还没存过。
    const [stored, setStored] = useState(script.saved ? script.source : null);
    const [revision, setRevision] = useState(script.revision);
    const [saving, setSaving] = useState(false);
    const [error, setError] = useState<ScriptError | null>(null);
    const [failure, setFailure] = useState<string | null>(null);
    const [notes, setNotes] = useState<string[] | null>(null); // null：还没存过
    const [jump, setJump] = useState(0);
    const [closing, setClosing] = useState(false);
    // 刚打开、一个字没改的新脚本，丢掉不用问。
    const dirty = !readOnly && text !== (stored ?? script.source);

    const report = useRef(onDirtyChange);
    report.current = onDirtyChange;
    useEffect(() => report.current(dirty), [dirty]);
    useEffect(() => () => report.current(false), []);

    async function save() {
        if (readOnly || saving || text === stored) return;
        setError(null);
        setNotes(null);
        if (new Blob([text]).size > MAX_SCRIPT_BYTES) {
            setFailure("没存成：脚本太长，最多 1 MiB");
            return;
        }
        setFailure(null);
        setSaving(true);
        try {
            const saved = await api.savePythonOperator(script.name, text, revision);
            setStored(text);
            setRevision(saved.operator.revision);
            setNotes(savedNotes(saved));
        } catch (e) {
            const wrong = e instanceof ApiError ? scriptErrorOf(e) : null;
            if (wrong === null) {
                setFailure(failureText(e));
            } else {
                setError(wrong);
                setJump((n) => n + 1);
            }
        } finally {
            setSaving(false);
        }
    }

    return (
        <section className="script-editor" data-testid="script-editor">
            <header>
                <button type="button" onClick={() => (dirty ? setClosing(true) : onClose())}>
                    回列表
                </button>
                <h2>{script.name}.py</h2>
                {dirty && <span className="script-unsaved">有改动没存</span>}
                <button
                    type="button"
                    onClick={() =>
                        saveBlob(new Blob([text], { type: "text/x-python" }), `${script.name}.py`)
                    }
                >
                    下载
                </button>
                {!readOnly && (
                    <button
                        type="button"
                        className="primary"
                        disabled={saving || text === stored}
                        title="Ctrl+S"
                        onClick={() => void save()}
                    >
                        {saving ? "正在检查…" : "保存"}
                    </button>
                )}
            </header>
            <CodeArea
                label="脚本"
                text={text}
                readOnly={readOnly || saving}
                errorLine={error?.line ?? null}
                jumpKey={jump}
                onChange={setText}
                onSave={() => void save()}
            />
            {error !== null && (
                <div className="error" role="alert" data-testid="script-error">
                    <p>
                        没存，脚本有错。{error.line !== null && `第 ${error.line} 行：`}
                        {error.message}
                        {error.line !== null && (
                            <button type="button" onClick={() => setJump((n) => n + 1)}>
                                跳到这一行
                            </button>
                        )}
                    </p>
                    {error.traceback !== "" && (
                        <details>
                            <summary>完整的报错</summary>
                            <pre className="job-log-text">{error.traceback}</pre>
                        </details>
                    )}
                </div>
            )}
            {failure !== null && (
                <p className="error" role="alert">
                    {failure}
                </p>
            )}
            {notes !== null && !dirty && (
                <div role="status" data-testid="script-saved">
                    <p>存好了，流程编辑器的算子列表里就有。</p>
                    {notes.map((note) => (
                        <p key={note} className="script-note">
                            {note}
                        </p>
                    ))}
                </div>
            )}
            {!readOnly && (
                <p className="param-note">
                    存的时候先检查一遍，有错不会存。脚本能读写这台电脑上的普通文件、能联网，来路不明的不要放进来。
                </p>
            )}
            {closing && (
                <ConfirmDialog
                    title="回列表"
                    message="脚本有改动还没保存，回列表会丢掉这些改动。"
                    confirmText="丢掉改动"
                    onConfirm={onClose}
                    onCancel={() => setClosing(false)}
                />
            )}
        </section>
    );
}
