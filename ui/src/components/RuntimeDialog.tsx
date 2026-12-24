// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 装显卡加速的运行库：它的许可证和本软件不同，安装包不带，所以给出下载地址，用户在任何一台能上网的电脑上下好，再在这里
// 选那个文件。要先同意 NVIDIA 的许可协议；内容由服务核对。

import { type FormEvent, useState } from "react";
import { updateAcceleration } from "../accelerationState";
import { runtimeFileProblem } from "../acceleration";
import { api } from "../api/client";
import { ApiError, describeError } from "../api/errors";
import type { Acceleration } from "../api/types";
import { useFileUpload } from "../fileUpload";
import { sizeText } from "../models";
import { ModalDialog } from "./ModalDialog";

const SOURCE_TEXT = { china: "国内镜像", official: "官方网站（PyPI）" };

interface Props {
    acceleration: Acceleration;
    onClose(): void;
}

export function RuntimeDialog({ acceleration, onClose }: Props) {
    const upload = useFileUpload();
    const [file, setFile] = useState<File | null>(null);
    const [accepted, setAccepted] = useState(false);
    const [installing, setInstalling] = useState(false);
    const [error, setError] = useState<string | null>(null);
    const p = acceleration.package;
    if (p === null) return null;
    const problem = file === null ? null : runtimeFileProblem(acceleration, file);
    const busy = upload.progress !== null || installing;

    async function submit(e: FormEvent) {
        e.preventDefault();
        if (file === null || problem !== null || !accepted || busy) return;
        setError(null);
        try {
            const id = await upload.send(file);
            setInstalling(true);
            const next = await api.installRuntime(id);
            upload.forget();
            updateAcceleration(next);
            onClose();
        } catch (err) {
            if (err instanceof DOMException && err.name === "AbortError") return;
            if (err instanceof ApiError && err.reason === "upload_not_found") upload.forget();
            setError(err instanceof ApiError ? describeError(err) : "读不了选的文件，请重新选");
            setInstalling(false);
        }
    }

    return (
        <ModalDialog title="装显卡加速的运行库" onCancel={onClose}>
            <form onSubmit={(e) => void submit(e)}>
                <p>
                    1. 下载 NVIDIA 的 TensorRT for RTX {p.version}（{sizeText(p.size_bytes)}
                    ）。这台电脑不能上网时，在别的电脑上下好，用 U 盘拷过来。
                </p>
                <p className="runtime-links">
                    {[...p.urls]
                        .sort((x, y) => x.source.localeCompare(y.source))
                        .map(({ source, url }) => (
                            <a key={source} href={url} target="_blank" rel="noreferrer">
                                从{SOURCE_TEXT[source]}下载
                            </a>
                        ))}
                </p>
                <p className="param-note runtime-file">{p.file}</p>
                <label>
                    2. 选下好的文件，不用解压
                    <input
                        type="file"
                        accept=".whl"
                        disabled={busy}
                        onChange={(e) => {
                            setFile(e.target.files?.[0] ?? null);
                            setError(null);
                        }}
                    />
                </label>
                {problem !== null && (
                    <p className="error" role="alert">
                        {problem}
                    </p>
                )}
                <p>
                    3. 看 NVIDIA 的许可协议：
                    <a href={p.license.url} target="_blank" rel="noreferrer">
                        {p.license.name}
                    </a>
                    。其中有一条：没有 NVIDIA 书面同意，不能公开测出来的速度。
                </p>
                <label className="accept-license">
                    <input
                        type="checkbox"
                        checked={accepted}
                        disabled={busy}
                        onChange={(e) => setAccepted(e.target.checked)}
                    />
                    我看过并同意这份许可协议
                </label>
                {busy && (
                    <div className="import-progress">
                        <progress value={upload.progress ?? 1} aria-label="上传进度" />
                        {upload.progress === null
                            ? "传完了，正在核对和安装"
                            : `正在上传 ${Math.floor(upload.progress * 100)}%`}
                    </div>
                )}
                {error !== null && (
                    <p className="error" role="alert">
                        {error}
                    </p>
                )}
                <div className="actions">
                    <button type="button" disabled={installing} onClick={onClose}>
                        取消
                    </button>
                    <button
                        type="submit"
                        className="primary"
                        disabled={busy || file === null || problem !== null || !accepted}
                    >
                        安装
                    </button>
                </div>
            </form>
        </ModalDialog>
    );
}
