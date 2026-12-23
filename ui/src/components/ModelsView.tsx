// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 模型库：左边是列表，右边是选中的模型：元数据、训练结果，下载、删除。工程师能导入、下载、删除，
// 操作工只能看。官方权重转出来的模型标“仅测试”。

import { useEffect, useState } from "react";
import { api } from "../api/client";
import { ApiError, describeError } from "../api/errors";
import type { ModelDetail, ModelInfo } from "../api/types";
import { useModels } from "../modelList";
import {
    classNames,
    classResults,
    countText,
    problemImages,
    problemText,
    sizeText,
    taskText,
} from "../models";
import "../models.css";
import { formatNumber, timeText } from "../text";
import { ConfirmDialog } from "./ConfirmDialog";
import { ImportModelDialog } from "./ImportModelDialog";

const MAX_PROBLEM_IMAGES = 200;

const errorText = (e: unknown) => (e instanceof ApiError ? describeError(e) : "操作没成功");

export function EvaluationBadge() {
    return (
        <span className="evaluation-only" title="只能用来开发测试，不能用在交付的产品上">
            仅测试
        </span>
    );
}

function inputText(model: ModelInfo): string {
    return model.meta === null ? "—" : `${model.meta.input_width} × ${model.meta.input_height}`;
}

function sourceText(model: ModelInfo): string {
    return model.meta?.source || "—";
}

// 让浏览器把内存里的文件存到“下载”文件夹。
function saveBlob(blob: Blob, name: string): void {
    const url = URL.createObjectURL(blob);
    const a = document.createElement("a");
    a.href = url;
    a.download = name;
    a.click();
    // 马上收回的话，有的浏览器还没开始存。
    setTimeout(() => URL.revokeObjectURL(url), 60_000);
}

interface DetailProps {
    model: ModelInfo;
    canEdit: boolean;
    onDeleted(): void;
}

function ModelPanel({ model, canEdit, onDeleted }: DetailProps) {
    const [detail, setDetail] = useState<ModelDetail | null>(null);
    const [error, setError] = useState<string | null>(null);
    const [busy, setBusy] = useState<string | null>(null);
    const [confirming, setConfirming] = useState(false);

    useEffect(() => {
        let cancelled = false;
        api.model(model.name).then(
            (r) => {
                if (!cancelled) setDetail(r.model);
            },
            (e: unknown) => {
                if (!cancelled) setError(errorText(e));
            },
        );
        return () => {
            cancelled = true;
        };
    }, [model.name]);

    async function run(what: string, action: () => Promise<void>) {
        setBusy(what);
        setError(null);
        try {
            await action();
        } catch (e) {
            const usedBy = e instanceof ApiError ? (e.body as { used_by?: string[] } | null) : null;
            const who = usedBy?.used_by?.join("、") ?? "";
            setError(who === "" ? errorText(e) : `工位 ${who} 的流程${errorText(e)}`);
        } finally {
            setBusy(null);
        }
    }

    // 文件名前面加上模型名：几个模型下到同一个文件夹时分得清。
    async function download() {
        const files = ["model.onnx", "model.json"];
        if (detail !== null && detail.report !== null) files.push("train_report.json");
        for (const file of files) {
            saveBlob(await api.modelFile(model.name, file), `${model.name}.${file}`);
        }
    }

    async function remove() {
        await api.deleteModel(model.name);
        onDeleted();
    }

    const names = classNames(model);
    const problem = problemText(model);
    const results = classResults(detail?.report);
    const problems = problemImages(detail?.report);
    return (
        <aside className="model-detail" aria-label="模型详情" data-testid="model-detail">
            <h3>
                {model.name} {model.evaluation_only && <EvaluationBadge />}
            </h3>
            {model.evaluation_only && (
                <p className="error">只能用来开发测试，不能用在交付的产品上。</p>
            )}
            {problem !== null && <p className="error">用不了：{problem}</p>}
            <dl className="facts">
                <dt>任务</dt>
                <dd>{taskText(model.meta?.task)}</dd>
                <dt>模型</dt>
                <dd>{model.meta?.architecture ?? "—"}</dd>
                <dt>输入尺寸</dt>
                <dd>{inputText(model)}</dd>
                <dt>类别（{names.length}）</dt>
                <dd className="model-classes">{names.length === 0 ? "—" : names.join("、")}</dd>
                <dt>来源</dt>
                <dd>{sourceText(model)}</dd>
                <dt>许可证</dt>
                <dd>{model.meta?.license ?? "—"}</dd>
                <dt>用在工位</dt>
                <dd>{model.used_by.length === 0 ? "没有在用" : model.used_by.join("、")}</dd>
                <dt>建议阈值</dt>
                <dd>{formatNumber(model.suggested_threshold)}</dd>
                <dt>文件</dt>
                <dd className="model-path">{model.path}</dd>
            </dl>
            {results.length > 0 && (
                <>
                    <h4>训练后在验证图上的结果</h4>
                    <table data-testid="model-results">
                        <thead>
                            <tr>
                                <th>类别</th>
                                <th>目标数</th>
                                <th>漏检</th>
                                <th>误报</th>
                            </tr>
                        </thead>
                        <tbody>
                            {results.map((r) => (
                                <tr key={r.name}>
                                    <td>{r.name}</td>
                                    <td>{r.objects}</td>
                                    <td>{r.missed}</td>
                                    <td>{r.falseAlarms}</td>
                                </tr>
                            ))}
                        </tbody>
                    </table>
                </>
            )}
            {problems.length > 0 && (
                <details className="problem-images">
                    <summary>有漏检、误报的验证图（{problems.length} 张）</summary>
                    <ul>
                        {problems.slice(0, MAX_PROBLEM_IMAGES).map((p) => (
                            <li key={p.image}>
                                {p.image}
                                <span>
                                    {p.missed.length > 0 && `漏 ${countText(p.missed)} `}
                                    {p.falseAlarms.length > 0 && `误报 ${countText(p.falseAlarms)}`}
                                </span>
                            </li>
                        ))}
                    </ul>
                </details>
            )}
            {error !== null && (
                <p className="error" role="alert" data-testid="model-error">
                    {error}
                </p>
            )}
            {canEdit && (
                <div className="actions">
                    <button
                        type="button"
                        disabled={busy !== null || model.problem !== null || detail === null}
                        onClick={() => void run("download", download)}
                    >
                        {busy === "download" ? "正在下载…" : "下载"}
                    </button>
                    <button
                        type="button"
                        className="danger"
                        disabled={busy !== null || model.used_by.length > 0}
                        title={model.used_by.length > 0 ? "还有流程在用，不能删" : undefined}
                        onClick={() => setConfirming(true)}
                    >
                        删除
                    </button>
                </div>
            )}
            {confirming && (
                <ConfirmDialog
                    title={`删除模型“${model.name}”？`}
                    message="模型文件会从这台电脑上删掉，不能恢复。"
                    confirmText="删除"
                    onCancel={() => setConfirming(false)}
                    onConfirm={() => {
                        setConfirming(false);
                        void run("delete", remove);
                    }}
                />
            )}
        </aside>
    );
}

interface Props {
    canEdit: boolean;
    selected: string | null; // 选中的模型的名字
    onSelect(name: string | null): void;
}

export function ModelsView({ canEdit, selected, onSelect }: Props) {
    const { models, error, reload } = useModels();
    const [importing, setImporting] = useState(false);
    const current = models?.find((m) => m.name === selected);

    return (
        <section className="models-view">
            <header>
                <h2>模型库</h2>
                {canEdit && (
                    <button type="button" className="primary" onClick={() => setImporting(true)}>
                        导入模型
                    </button>
                )}
            </header>
            {error !== null && (
                <p className="error" role="alert">
                    {error}
                    <button type="button" onClick={reload}>
                        再读一次
                    </button>
                </p>
            )}
            {models === null && error === null && <p className="placeholder">正在读模型库…</p>}
            {models !== null && models.length === 0 && (
                <p className="placeholder" data-testid="no-models">
                    还没有模型。
                    {canEdit &&
                        "点“导入模型”，选训练电脑上下载的 model.onnx 和 model.json，放进这台电脑。"}
                </p>
            )}
            {models !== null && models.length > 0 && (
                <div className="models-body">
                    <div className="model-list">
                        <table data-testid="models">
                            <thead>
                                <tr>
                                    <th>名字</th>
                                    <th>任务</th>
                                    <th>输入尺寸</th>
                                    <th>类别</th>
                                    <th>来源</th>
                                    <th>用在工位</th>
                                    <th>大小</th>
                                    <th>日期</th>
                                </tr>
                            </thead>
                            <tbody>
                                {models.map((m) => (
                                    <tr
                                        key={m.name}
                                        className={m.name === selected ? "selected" : undefined}
                                        onClick={() => onSelect(m.name)}
                                    >
                                        <td>
                                            <button
                                                type="button"
                                                className="model-name"
                                                aria-pressed={m.name === selected}
                                            >
                                                {m.name}
                                            </button>
                                            {m.evaluation_only && <EvaluationBadge />}
                                            {m.problem !== null && (
                                                <span
                                                    className="model-broken"
                                                    title={problemText(m) ?? ""}
                                                >
                                                    用不了
                                                </span>
                                            )}
                                        </td>
                                        <td>{taskText(m.meta?.task)}</td>
                                        <td>{inputText(m)}</td>
                                        <td className="model-cut" title={classNames(m).join("、")}>
                                            {classNames(m).join("、") || "—"}
                                        </td>
                                        <td className="model-cut" title={m.meta?.source}>
                                            {sourceText(m)}
                                        </td>
                                        <td>{m.used_by.join("、") || "—"}</td>
                                        <td>{sizeText(m.size_bytes)}</td>
                                        <td title={timeText(m.time)}>
                                            {timeText(m.time).slice(0, 10)}
                                        </td>
                                    </tr>
                                ))}
                            </tbody>
                        </table>
                    </div>
                    {current !== undefined ? (
                        <ModelPanel
                            key={`${current.name}\n${current.time}`}
                            model={current}
                            canEdit={canEdit}
                            onDeleted={() => {
                                onSelect(null);
                                reload();
                            }}
                        />
                    ) : (
                        <p className="placeholder model-detail">点一个模型，在这里看详情。</p>
                    )}
                </div>
            )}
            {importing && (
                <ImportModelDialog
                    onCancel={() => setImporting(false)}
                    onDone={(model) => {
                        setImporting(false);
                        onSelect(model.name);
                        reload();
                    }}
                />
            )}
        </section>
    );
}
