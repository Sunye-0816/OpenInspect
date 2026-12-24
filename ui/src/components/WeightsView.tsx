// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// “权重”：训练、转换和标注助手能用的公开权重（docs/api/service-api.md 3.21）。联网下载，或者选在别的
// 电脑上下好的文件。只能用来测试的标红，下载前要勾上那句话。SAM 3 要自己申请，只能从文件导入，导入前要
// 同意许可证。下好的官方权重和自己的 .pth 从这里转换成模型。

import { type FormEvent, useCallback, useEffect, useState } from "react";
import { api } from "../api/client";
import { ApiError, describeError } from "../api/errors";
import type { WeightsInfo } from "../api/types";
import { useFileUpload } from "../fileUpload";
import { sizeText, taskText } from "../models";
import { EVALUATION_ONLY_TEXT } from "../training";
import { updateJob } from "../trainingJob";
import { ConfirmDialog } from "./ConfirmDialog";
import { ConvertDialog } from "./ConvertDialog";
import { ModalDialog } from "./ModalDialog";
import { EvaluationBadge } from "./ModelsView";

const USE_TEXT: Record<WeightsInfo["use"], string> = {
    init: "训练从它开始，训练出的模型可以交付",
    convert: "转换成模型试效果、测速度，不能交付",
    annotate: "标注助手：点一下出轮廓",
};

const errorText = (e: unknown) => (e instanceof ApiError ? describeError(e) : "操作没成功");

interface FetchProps {
    weights: WeightsInfo;
    fromFile: boolean;
    onDone(): void;
    onCancel(): void;
}

function FetchWeightsDialog({ weights, fromFile, onDone, onCancel }: FetchProps) {
    const [file, setFile] = useState<File | null>(null);
    // 勾上了那句话：只能测试的权重，或者许可证。
    const [accepted, setAccepted] = useState(false);
    const [starting, setStarting] = useState(false);
    const [error, setError] = useState<string | null>(null);
    const upload = useFileUpload();

    async function submit(e: FormEvent) {
        e.preventDefault();
        setStarting(true);
        setError(null);
        try {
            const id = file === null ? undefined : await upload.send(file);
            const { job } = await api.startTrainingJob({
                kind: "fetch_weights",
                weights: weights.id,
                upload: id,
                accept_evaluation_only: weights.evaluation_only && accepted,
                accept_license: weights.gated === true ? accepted : undefined,
            });
            upload.forget();
            updateJob(job);
            onDone();
        } catch (err) {
            if (err instanceof ApiError && err.reason === "upload_not_found") upload.forget();
            setError(errorText(err));
            setStarting(false);
        }
    }

    const title = fromFile ? `从文件导入 ${weights.id}` : `下载 ${weights.id}`;
    const mustAccept = weights.evaluation_only || weights.gated === true;
    return (
        <ModalDialog title={title} onCancel={onCancel}>
            <form onSubmit={(e) => void submit(e)}>
                {!fromFile && (
                    <p>
                        {weights.size_bytes === null
                            ? "文件有几百 MB，"
                            : `文件有 ${sizeText(weights.size_bytes)}，`}
                        关掉这个页面照样下载。连不上网的电脑请用“从文件导入”。
                    </p>
                )}
                {weights.gated === true && (
                    <p>
                        这个权重要先在
                        <a href={weights.url} target="_blank" rel="noreferrer">
                            发布页
                        </a>
                        上登录、填表申请，Meta
                        批准以后才能下载。许可证允许商用，不许用在军事、武器、核和间谍
                        用途，也不许用在受贸易管制的用途。
                    </p>
                )}
                {fromFile && (
                    <>
                        <p>
                            在能上网的电脑上从
                            <a href={weights.download_url} target="_blank" rel="noreferrer">
                                这个地址
                            </a>
                            下好文件，拷过来在这里选。服务会核对校验值，不是这个文件就不收。
                        </p>
                        <label>
                            权重文件
                            <input
                                type="file"
                                accept=".pth,.pt,.safetensors"
                                disabled={starting}
                                onChange={(e) => setFile(e.target.files?.[0] ?? null)}
                            />
                        </label>
                    </>
                )}
                {weights.evaluation_only && (
                    <label className="accept-evaluation">
                        <input
                            type="checkbox"
                            checked={accepted}
                            disabled={starting}
                            onChange={(e) => setAccepted(e.target.checked)}
                        />
                        {EVALUATION_ONLY_TEXT}
                    </label>
                )}
                {weights.gated === true && (
                    <label className="accept-license">
                        <input
                            type="checkbox"
                            checked={accepted}
                            disabled={starting}
                            onChange={(e) => setAccepted(e.target.checked)}
                        />
                        <span>
                            我看过并同意
                            <a href={weights.license_url} target="_blank" rel="noreferrer">
                                它的许可证
                            </a>
                        </span>
                    </label>
                )}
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
                        disabled={
                            starting || (fromFile && file === null) || (mustAccept && !accepted)
                        }
                    >
                        {fromFile ? "导入" : "下载"}
                    </button>
                </div>
            </form>
        </ModalDialog>
    );
}

type Asking =
    | { what: "download" | "file" | "convert" | "delete"; weights: WeightsInfo }
    | { what: "convert"; weights: null };

interface Props {
    // 任务开始、结束时会变，变了就重新读列表。
    phase: string;
    // 现在不能开始任务的原因，能开始时为 null。
    blocked: string | null;
}

export function WeightsView({ phase, blocked }: Props) {
    const [list, setList] = useState<WeightsInfo[] | null>(null);
    const [error, setError] = useState<string | null>(null);
    const [asking, setAsking] = useState<Asking | null>(null);
    const [loads, setLoads] = useState(0);
    const reload = useCallback(() => setLoads((n) => n + 1), []);
    const close = () => setAsking(null);

    useEffect(() => {
        let cancelled = false;
        api.weights().then(
            (r) => {
                if (!cancelled) setList(r.weights);
            },
            (e: unknown) => {
                if (!cancelled) setError(errorText(e));
            },
        );
        return () => {
            cancelled = true;
        };
    }, [phase, loads]);

    async function remove(id: string) {
        close();
        setError(null);
        try {
            await api.deleteWeights(id);
        } catch (e) {
            setError(errorText(e));
        }
        reload();
    }

    return (
        <section className="weights-view">
            <header>
                <p>自己训练出的 .pth 也能转换成检测能用的模型，转换好了自动进模型库。</p>
                <button
                    type="button"
                    disabled={blocked !== null}
                    title={blocked ?? undefined}
                    onClick={() => setAsking({ what: "convert", weights: null })}
                >
                    转换自己的 .pth
                </button>
            </header>
            {error !== null && (
                <p className="error" role="alert">
                    {error}
                </p>
            )}
            {list === null && error === null && <p className="placeholder">正在读权重清单…</p>}
            {list !== null && (
                <table data-testid="weights">
                    <thead>
                        <tr>
                            <th>权重</th>
                            <th>用来做什么</th>
                            <th>任务</th>
                            <th>许可证</th>
                            <th>大小</th>
                            <th />
                        </tr>
                    </thead>
                    <tbody>
                        {list.map((w) => (
                            <tr key={w.id}>
                                <td>
                                    <a href={w.url} target="_blank" rel="noreferrer">
                                        {w.id}
                                    </a>
                                    {w.evaluation_only && <EvaluationBadge />}
                                </td>
                                <td>
                                    {USE_TEXT[w.use]}
                                    {w.id === "sam3" && "，还能找出图里相同的、自动标一批图"}
                                </td>
                                <td>{w.tasks.map(taskText).join("、")}</td>
                                <td>{w.license}</td>
                                <td>{w.size_bytes === null ? "—" : sizeText(w.size_bytes)}</td>
                                <td className="row-actions">
                                    {w.state === "missing" ? (
                                        <>
                                            {w.gated !== true && (
                                                <button
                                                    type="button"
                                                    disabled={blocked !== null}
                                                    title={blocked ?? undefined}
                                                    onClick={() =>
                                                        setAsking({ what: "download", weights: w })
                                                    }
                                                >
                                                    下载
                                                </button>
                                            )}
                                            <button
                                                type="button"
                                                disabled={blocked !== null}
                                                title={blocked ?? undefined}
                                                onClick={() =>
                                                    setAsking({ what: "file", weights: w })
                                                }
                                            >
                                                从文件导入
                                            </button>
                                        </>
                                    ) : (
                                        <>
                                            <span className="weights-ready">已下好</span>
                                            {w.use === "convert" && (
                                                <button
                                                    type="button"
                                                    disabled={blocked !== null}
                                                    title={blocked ?? undefined}
                                                    onClick={() =>
                                                        setAsking({ what: "convert", weights: w })
                                                    }
                                                >
                                                    转换
                                                </button>
                                            )}
                                            <button
                                                type="button"
                                                onClick={() =>
                                                    setAsking({ what: "delete", weights: w })
                                                }
                                            >
                                                删除
                                            </button>
                                        </>
                                    )}
                                </td>
                            </tr>
                        ))}
                    </tbody>
                </table>
            )}
            {asking?.what === "delete" && (
                <ConfirmDialog
                    title={`删除权重 ${asking.weights.id}？`}
                    message="以后要用得重新下载。用它转换、训练出的模型不受影响。"
                    confirmText="删除"
                    onCancel={close}
                    onConfirm={() => void remove(asking.weights.id)}
                />
            )}
            {asking?.what === "convert" && (
                <ConvertDialog weights={asking.weights} onDone={close} onCancel={close} />
            )}
            {(asking?.what === "download" || asking?.what === "file") && (
                <FetchWeightsDialog
                    weights={asking.weights}
                    fromFile={asking.what === "file"}
                    onDone={close}
                    onCancel={close}
                />
            )}
        </section>
    );
}
