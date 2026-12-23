// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 转换：把下好的官方权重，或者自己训练出的 .pth，变成检测能用的模型（model.onnx 加 model.json），做完
// 自动进模型库。自己的 .pth 必须写清许可证和来源；传上来的其实是官方权重时，训练程序会认出来。

import { type FormEvent, useState } from "react";
import { api } from "../api/client";
import { ApiError, describeError } from "../api/errors";
import type { TrainingJobRequest, WeightsInfo } from "../api/types";
import { useFileUpload } from "../fileUpload";
import { MAX_UPLOAD_BYTES, modelNameError, taskText } from "../models";
import { EVALUATION_ONLY_TEXT, MODEL_SIZES } from "../training";
import { updateJob } from "../trainingJob";
import { ModalDialog } from "./ModalDialog";

interface Props {
    // 转换哪个官方权重；null 是转换自己的 .pth。
    weights: WeightsInfo | null;
    onDone(): void;
    onCancel(): void;
}

export function ConvertDialog({ weights, onDone, onCancel }: Props) {
    const [file, setFile] = useState<File | null>(null);
    const [variant, setVariant] = useState(weights?.variant ?? "");
    const [name, setName] = useState(weights?.id ?? "");
    const [license, setLicense] = useState("");
    const [source, setSource] = useState("");
    const [accepted, setAccepted] = useState(false);
    const [starting, setStarting] = useState(false);
    const [error, setError] = useState<string | null>(null);
    const upload = useFileUpload();

    function problem(): string | null {
        if (weights === null) {
            if (file === null) return "还没选 .pth 文件";
            if (file.size > MAX_UPLOAD_BYTES) return `${file.name} 超过 2 GB`;
            if (variant === "") return "还没选尺寸";
            if (license.trim() === "") return "还没填许可证";
            if (source.trim() === "") return "还没填来源";
        }
        const wrong = modelNameError(name);
        return wrong === null ? null : `名字${wrong}`;
    }

    async function start(): Promise<void> {
        const request: TrainingJobRequest = {
            kind: "convert",
            model: name,
            variant,
            accept_evaluation_only: accepted,
        };
        if (weights !== null) request.weights = weights.id;
        else if (file !== null) {
            request.upload = await upload.send(file);
            request.license = license.trim();
            request.source = source.trim();
        }
        const { job } = await api.startTrainingJob(request);
        upload.forget();
        updateJob(job);
    }

    async function submit(e: FormEvent) {
        e.preventDefault();
        const wrong = problem();
        setError(wrong);
        if (wrong !== null) return;
        setStarting(true);
        try {
            await start();
            onDone();
        } catch (err) {
            if (err instanceof ApiError && err.reason === "upload_not_found") upload.forget();
            setError(err instanceof ApiError ? describeError(err) : "读不了选的文件，请重新选");
            setStarting(false);
        }
    }

    const title = weights === null ? "转换自己的 .pth" : `转换 ${weights.id}`;
    return (
        <ModalDialog title={title} onCancel={onCancel}>
            <form onSubmit={(e) => void submit(e)}>
                {weights === null && (
                    <>
                        <label>
                            检查点文件
                            <input
                                type="file"
                                accept=".pth,.pt"
                                disabled={starting}
                                onChange={(e) => {
                                    setFile(e.target.files?.[0] ?? null);
                                    setError(null);
                                }}
                            />
                        </label>
                        <label>
                            训练时用的尺寸
                            <select
                                value={variant}
                                disabled={starting}
                                onChange={(e) => setVariant(e.target.value)}
                            >
                                <option value="">请选择</option>
                                {["detect", "segment"].map((task) => (
                                    <optgroup key={task} label={taskText(task)}>
                                        {MODEL_SIZES.filter((s) => s.task === task).map((s) => (
                                            <option key={s.variant} value={s.variant}>
                                                {s.variant}（输入 {s.input} × {s.input}）
                                            </option>
                                        ))}
                                    </optgroup>
                                ))}
                            </select>
                        </label>
                        <label>
                            许可证
                            <input
                                type="text"
                                value={license}
                                disabled={starting}
                                spellCheck={false}
                                placeholder="例如 Apache-2.0"
                                onChange={(e) => setLicense(e.target.value)}
                            />
                        </label>
                        <label>
                            来源
                            <input
                                type="text"
                                value={source}
                                disabled={starting}
                                maxLength={150}
                                placeholder="谁、什么时候、用什么图片训练的"
                                onChange={(e) => setSource(e.target.value)}
                            />
                        </label>
                    </>
                )}
                <label>
                    模型的名字
                    <input
                        type="text"
                        value={name}
                        disabled={starting}
                        spellCheck={false}
                        autoComplete="off"
                        onChange={(e) => {
                            setName(e.target.value);
                            setError(null);
                        }}
                    />
                </label>
                {weights === null && (
                    <p className="param-note">
                        RF-DETR
                        的官方权重只能用来测试。选的文件要是官方权重，要勾上下面这句才能转换。
                    </p>
                )}
                <label className="accept-evaluation">
                    <input
                        type="checkbox"
                        checked={accepted}
                        disabled={starting}
                        onChange={(e) => setAccepted(e.target.checked)}
                    />
                    {EVALUATION_ONLY_TEXT}
                </label>
                {upload.progress !== null && (
                    <div className="import-progress">
                        <progress value={upload.progress} aria-label="上传进度" />
                        正在上传 {Math.floor(upload.progress * 100)}%
                    </div>
                )}
                {error !== null && (
                    <p className="error" role="alert">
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
                        disabled={starting || (weights !== null && !accepted)}
                    >
                        开始转换
                    </button>
                </div>
            </form>
        </ModalDialog>
    );
}
