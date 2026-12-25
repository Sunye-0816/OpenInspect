// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 脚本要用的别的包：看装了哪些、删，选下载好的 .whl 来装。工控机多半不上网，所以给出在别的电脑上下载的命令。
// 缺别的包时已经选好的留着，补选几个再点一次，传过的不重传。

import { type FormEvent, useEffect, useRef, useState } from "react";
import { api } from "../api/client";
import { ApiError } from "../api/errors";
import type { PythonPackage, PythonState } from "../api/types";
import { sizeText } from "../models";
import { downloadCommand, packageErrorText, pickWheels } from "../python";
import { ConfirmDialog } from "./ConfirmDialog";
import { ModalDialog } from "./ModalDialog";

const errorText = (e: unknown) =>
    e instanceof ApiError ? packageErrorText(e) : "读不了选的文件，请重新选";

interface Props {
    python: PythonState;
    onChanged(): void;
    onClose(): void;
}

export function PackagesDialog({ python, onChanged, onClose }: Props) {
    const [files, setFiles] = useState<File[]>([]);
    // 正在传时是传了的比例（0~1），传完等服务装时是 1；没在装时为 null。
    const [progress, setProgress] = useState<number | null>(null);
    const [removing, setRemoving] = useState<PythonPackage | null>(null); // 正在问要不要删
    const [busy, setBusy] = useState(false); // 正在删
    const [error, setError] = useState<string | null>(null);
    const uploads = useRef(new Map<File, string>()); // 传好了还没用的
    const installing = useRef(false); // 都传完了，服务正在用它们装
    const abort = useRef<AbortController | null>(null);

    // 不要了的让服务删掉；删不掉也没关系，服务 24 小时后自己清。
    function drop(file: File) {
        const id = uploads.current.get(file);
        if (id !== undefined) void api.deleteUpload(id).catch(() => undefined);
        uploads.current.delete(file);
    }

    useEffect(
        () => () => {
            abort.current?.abort();
            if (!installing.current) [...uploads.current.keys()].forEach(drop);
        },
        [],
    );

    function choose(list: FileList | null) {
        if (list === null || list.length === 0) return;
        const { wheels, problem } = pickWheels([...files, ...list]);
        setError(problem);
        if (wheels.length === 0) return;
        files.filter((f) => !wheels.includes(f)).forEach(drop);
        setFiles(wheels);
    }

    async function install(e: FormEvent) {
        e.preventDefault();
        if (files.length === 0 || progress !== null || busy) return;
        const control = new AbortController();
        abort.current = control;
        setError(null);
        setProgress(0);
        const total = files.reduce((sum, f) => sum + f.size, 0);
        let before = 0;
        try {
            for (const file of files) {
                if (!uploads.current.has(file)) {
                    const base = before;
                    const { id } = await api.upload(
                        file,
                        file.name,
                        (sent) => setProgress(Math.min(1, (base + sent) / total)),
                        control.signal,
                    );
                    uploads.current.set(file, id);
                }
                before += file.size;
                setProgress(before / total);
            }
            installing.current = true;
            await api.installPackages(files.map((f) => uploads.current.get(f)!));
            uploads.current.clear();
            setFiles([]);
            onChanged();
        } catch (err) {
            if (control.signal.aborted) return;
            if (err instanceof ApiError && err.reason === "upload_not_found") {
                uploads.current.clear();
            }
            setError(errorText(err));
        }
        installing.current = false;
        setProgress(null);
    }

    async function remove(name: string) {
        setRemoving(null);
        setError(null);
        setBusy(true);
        try {
            await api.removePackage(name);
            onChanged();
        } catch (err) {
            setError(errorText(err));
        }
        setBusy(false);
    }

    const working = busy || progress !== null;
    return (
        <ModalDialog title="脚本要用的别的包" className="packages-dialog" onCancel={onClose}>
            {python.packages.length === 0 ? (
                <p>软件自带 numpy 和 OpenCV，还没有装过别的。</p>
            ) : (
                <ul className="package-list" data-testid="packages">
                    {python.packages.map((p) => (
                        <li key={p.name}>
                            <span title={p.file}>
                                {p.name} {p.version}
                            </span>
                            <span>{sizeText(p.size_bytes)}</span>
                            <button type="button" disabled={working} onClick={() => setRemoving(p)}>
                                删除
                            </button>
                        </li>
                    ))}
                </ul>
            )}
            <form onSubmit={(e) => void install(e)}>
                <p>
                    要装新的：在能上网、装了 Python 的电脑上运行下面的命令，把 scikit-image
                    换成要装的包。它会把用到的别的包一起下到 wheels 文件夹。
                </p>
                <code className="package-command">
                    {downloadCommand(python.versions.python, "scikit-image")}
                </code>
                <label>
                    把下好的 .whl 文件全部选上
                    <input
                        type="file"
                        multiple
                        accept=".whl"
                        disabled={working}
                        onChange={(e) => {
                            choose(e.target.files);
                            e.target.value = ""; // 补选时同一个文件还能再选
                        }}
                    />
                </label>
                {files.length > 0 && (
                    <ul className="package-list" data-testid="picked-wheels">
                        {files.map((f) => (
                            <li key={f.name}>
                                <span title={f.name}>{f.name}</span>
                                <span>{sizeText(f.size)}</span>
                                <button
                                    type="button"
                                    disabled={working}
                                    onClick={() => {
                                        drop(f);
                                        setFiles(files.filter((other) => other !== f));
                                    }}
                                >
                                    不装
                                </button>
                            </li>
                        ))}
                    </ul>
                )}
                {progress !== null && (
                    <div className="import-progress">
                        <progress value={progress} aria-label="上传进度" />
                        {progress < 1
                            ? `正在上传 ${Math.floor(progress * 100)}%`
                            : "传完了，正在装，装好还要把脚本都读一遍"}
                    </div>
                )}
                {busy && <p className="param-note">正在删，删好还要把脚本都读一遍</p>}
                {error !== null && (
                    <p className="error" role="alert">
                        {error}
                    </p>
                )}
                <p className="param-note">
                    正在运行的工位接着用原来的，停止再开始才用新的。包的许可证让不让用，要自己看清楚。
                </p>
                <div className="actions">
                    <button type="button" onClick={onClose}>
                        关闭
                    </button>
                    <button
                        type="submit"
                        className="primary"
                        disabled={working || files.length === 0}
                    >
                        安装
                    </button>
                </div>
            </form>
            {removing !== null && (
                <ConfirmDialog
                    title={`删除 ${removing.name}？`}
                    message="用到它的脚本下次开始运行时就用不了了。"
                    confirmText="删除"
                    onCancel={() => setRemoving(null)}
                    onConfirm={() => void remove(removing.name)}
                />
            )}
        </ModalDialog>
    );
}
