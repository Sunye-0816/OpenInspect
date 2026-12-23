// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 导入模型：选 model.onnx 和 model.json（可以带上 train_report.json），起个名字，先把文件一个个传上去，再让
// 服务检查、放进模型库。名字重了之类的错改好再点一次，传过的文件不重传。

import { type FormEvent, useEffect, useRef, useState } from "react";
import { api } from "../api/client";
import { ApiError, describeError } from "../api/errors";
import type { ModelInfo } from "../api/types";
import {
    type ModelFileName,
    modelNameError,
    type PickedFile,
    type PickedModel,
    sizeText,
    sortPickedFiles,
} from "../models";

interface Picked extends PickedFile {
    file: File;
}

// model.json 只有几 KB，train_report.json 也不会超过这么多；再大的不读，当成不是 JSON。
const MAX_JSON_BYTES = 16 * 1024 * 1024;

async function readPicked(list: readonly File[]): Promise<Picked[]> {
    return Promise.all(
        list.map(async (file): Promise<Picked> => {
            const picked: Picked = { name: file.name, size: file.size, file };
            if (!/\.json$/i.test(file.name) || file.size > MAX_JSON_BYTES) return picked;
            try {
                picked.json = JSON.parse(await file.text());
            } catch {
                // 不是合法的 JSON，由 sortPickedFiles 说明。
            }
            return picked;
        }),
    );
}

function importError(e: unknown): string {
    if (!(e instanceof ApiError)) return "读不了选的文件，请重新选";
    // 哪里不对由服务的说明讲清楚（比如缺哪一项）。
    return e.reason === "bad_model" ? `模型文件不对：${e.message}` : describeError(e);
}

interface Props {
    onDone(model: ModelInfo): void;
    onCancel(): void;
}

export function ImportModelDialog({ onDone, onCancel }: Props) {
    const dialog = useRef<HTMLDialogElement>(null);
    const [picked, setPicked] = useState<PickedModel<Picked> | null>(null);
    const [name, setName] = useState("");
    // 正在传时是传了的比例（0~1），传完等服务检查时是 1；没在导入时为 null。
    const [progress, setProgress] = useState<number | null>(null);
    const [error, setError] = useState<string | null>(null);
    // 传好了还没用的文件的编号。
    const uploads = useRef(new Map<ModelFileName, string>());
    const abort = useRef<AbortController | null>(null);

    useEffect(() => {
        const d = dialog.current;
        if (d !== null && !d.open) d.showModal();
        const ids = uploads.current;
        return () => {
            abort.current?.abort();
            dropUploads(ids);
        };
    }, []);

    async function choose(list: FileList | null) {
        if (list === null || list.length === 0) return;
        dropUploads(uploads.current);
        setError(null);
        const model = sortPickedFiles(await readPicked([...list]));
        setPicked(model);
        setName(model.name);
    }

    async function submit(e: FormEvent) {
        e.preventDefault();
        if (picked === null || picked.problem !== null || progress !== null) return;
        const wrong = modelNameError(name);
        if (wrong !== null) {
            setError(`名字${wrong}`);
            return;
        }
        const control = new AbortController();
        abort.current = control;
        setError(null);
        const ids = uploads.current;
        const files = [...picked.files];
        const total = files.reduce((sum, [, f]) => sum + f.size, 0);
        let before = 0;
        setProgress(0);
        try {
            for (const [kind, { file }] of files) {
                if (!ids.has(kind)) {
                    const base = before;
                    const info = await api.upload(
                        file,
                        kind,
                        (sent) => setProgress(Math.min(1, (base + sent) / total)),
                        control.signal,
                    );
                    ids.set(kind, info.id);
                }
                before += file.size;
                setProgress(before / total);
            }
            const { model } = await api.importModel(name, Object.fromEntries(ids));
            ids.clear();
            onDone(model);
        } catch (err) {
            if (control.signal.aborted) return;
            if (err instanceof ApiError && err.reason === "upload_not_found") ids.clear();
            setError(importError(err));
            setProgress(null);
        }
    }

    const meta = picked?.files.get("model.json")?.json as { evaluation_only?: unknown } | undefined;
    const busy = progress !== null;
    return (
        <dialog
            ref={dialog}
            className="confirm-dialog import-model"
            aria-label="导入模型"
            onCancel={(e) => {
                e.preventDefault();
                onCancel();
            }}
        >
            <h2>导入模型</h2>
            <form onSubmit={(e) => void submit(e)}>
                <label>
                    模型文件
                    <input
                        type="file"
                        multiple
                        accept=".onnx,.json"
                        disabled={busy}
                        onChange={(e) => void choose(e.target.files)}
                    />
                </label>
                <p className="param-note">
                    一起选 model.onnx 和 model.json；有 train_report.json
                    的也选上，能看训练结果和建议阈值。
                </p>
                {picked !== null && picked.files.size > 0 && (
                    <ul className="import-files" data-testid="import-files">
                        {[...picked.files].map(([kind, f]) => (
                            <li key={kind}>
                                {kind}
                                <span className="picked-name" title={f.name}>
                                    {f.name === kind ? "" : f.name}
                                </span>
                                <span>{sizeText(f.size)}</span>
                            </li>
                        ))}
                    </ul>
                )}
                {picked?.problem != null && (
                    <p className="error" role="alert">
                        {picked.problem}
                    </p>
                )}
                {meta?.evaluation_only === true && (
                    <p className="error">这个模型仅供测试，不能用在交付的产品上。</p>
                )}
                <label>
                    名字
                    <input
                        type="text"
                        value={name}
                        disabled={busy}
                        spellCheck={false}
                        autoComplete="off"
                        onChange={(e) => {
                            setName(e.target.value);
                            setError(null);
                        }}
                    />
                </label>
                {busy && (
                    <div className="import-progress">
                        <progress value={progress} aria-label="上传进度" />
                        {progress < 1
                            ? `正在上传 ${Math.floor(progress * 100)}%`
                            : "传完了，正在检查"}
                    </div>
                )}
                {error !== null && (
                    <p className="error" role="alert" data-testid="import-error">
                        {error}
                    </p>
                )}
                <div className="actions">
                    <button type="button" onClick={onCancel}>
                        取消
                    </button>
                    <button
                        type="submit"
                        className="primary"
                        disabled={busy || picked === null || picked.problem !== null}
                    >
                        导入
                    </button>
                </div>
            </form>
        </dialog>
    );
}

// 不要了的文件让服务删掉；删不掉也没关系，服务 24 小时后自己清。
function dropUploads(ids: Map<ModelFileName, string>): void {
    for (const id of ids.values()) void api.deleteUpload(id).catch(() => undefined);
    ids.clear();
}
