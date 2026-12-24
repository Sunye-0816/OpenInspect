// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 数据集：训练用的图片。左边是列表，右边是选中的那个：每个类别多少张、哪个文件有问题，检查、补文件、删除。

import { useEffect, useState } from "react";
import { api } from "../api/client";
import { ApiError, describeError } from "../api/errors";
import type { DatasetInfo, RunStateName } from "../api/types";
import {
    DATASET_KIND_TEXT,
    DATASET_STATE_TEXT,
    problemPlace,
    problemText,
    summaryText,
} from "../datasets";
import { sizeText } from "../models";
import { timeText } from "../text";
import { updateJob } from "../trainingJob";
import { AddDatasetDialog } from "./AddDatasetDialog";
import { AnnotatePage } from "./AnnotatePage";
import { ConfirmDialog } from "./ConfirmDialog";
import { PrelabelDialog } from "./PrelabelDialog";

const errorText = (e: unknown) => (e instanceof ApiError ? describeError(e) : "操作没成功");

interface PanelProps {
    dataset: DatasetInfo;
    blocked: string | null;
    onAnnotate(): void;
    onPrelabel(): void;
    onAddFiles(): void;
    onDeleted(): void;
}

function DatasetPanel(props: PanelProps) {
    const { dataset, blocked, onAnnotate, onPrelabel, onAddFiles, onDeleted } = props;
    const [detail, setDetail] = useState<DatasetInfo | null>(null);
    const [error, setError] = useState<string | null>(null);
    const [deleting, setDeleting] = useState(false);
    const checking = dataset.state === "checking";

    useEffect(() => {
        let cancelled = false;
        api.dataset(dataset.name).then(
            (r) => {
                if (!cancelled) setDetail(r.dataset);
            },
            (e: unknown) => {
                if (!cancelled) setError(errorText(e));
            },
        );
        return () => {
            cancelled = true;
        };
    }, [dataset]);

    async function run(action: () => Promise<void>) {
        setError(null);
        try {
            await action();
        } catch (e) {
            setError(errorText(e));
        }
    }

    const classes = dataset.summary?.classes ?? [];
    const problems = detail?.problems ?? [];
    return (
        <aside className="model-detail" aria-label="数据集详情" data-testid="dataset-detail">
            <h3>{dataset.name}</h3>
            <dl className="facts">
                <dt>用途</dt>
                <dd>{DATASET_KIND_TEXT[dataset.kind]}</dd>
                <dt>状态</dt>
                <dd>{DATASET_STATE_TEXT[dataset.state]}</dd>
                <dt>大小</dt>
                <dd>{sizeText(dataset.size_bytes)}</dd>
            </dl>
            {dataset.summary !== null && <p>{summaryText(dataset)}</p>}
            {classes.length > 0 && (
                <table data-testid="dataset-classes">
                    <thead>
                        <tr>
                            <th>类别</th>
                            <th>目标数</th>
                            <th>图片数</th>
                        </tr>
                    </thead>
                    <tbody>
                        {classes.map((c) => (
                            <tr key={c.name}>
                                <td>{c.name}</td>
                                <td>{c.objects}</td>
                                <td>{c.images}</td>
                            </tr>
                        ))}
                    </tbody>
                </table>
            )}
            {problems.length > 0 && (
                <>
                    <h4>要改的问题（{dataset.problem_count}）</h4>
                    <ul className="dataset-problems" data-testid="dataset-problems">
                        {problems.map((p, i) => (
                            <li key={i} title={p.message}>
                                {problemText(p)}
                                <span>{problemPlace(p)}</span>
                            </li>
                        ))}
                    </ul>
                    <p className="param-note">
                        {dataset.problem_count > problems.length &&
                            `只列出前 ${problems.length} 个。`}
                        {dataset.labeled_here
                            ? "在“标注”里改好，再检查一遍。"
                            : "改好以后点“补充文件”传改过的文件夹，再检查一遍。"}
                    </p>
                </>
            )}
            {error !== null && (
                <p className="error" role="alert">
                    {error}
                </p>
            )}
            <div className="actions">
                {(dataset.state === "unchecked" || dataset.state === "invalid") && (
                    <button
                        type="button"
                        className="primary"
                        disabled={blocked !== null}
                        title={blocked ?? undefined}
                        onClick={() =>
                            void run(async () => {
                                const { job } = await api.startTrainingJob({
                                    kind: "check_dataset",
                                    dataset: dataset.name,
                                });
                                updateJob(job);
                            })
                        }
                    >
                        检查
                    </button>
                )}
                {dataset.kind === "labeled" && (
                    <>
                        <button type="button" onClick={onAnnotate}>
                            标注
                        </button>
                        <button
                            type="button"
                            disabled={blocked !== null}
                            title={blocked ?? "把没标的图先标一遍，你再一张一张确认"}
                            onClick={onPrelabel}
                        >
                            自动标
                        </button>
                    </>
                )}
                <button type="button" disabled={checking} onClick={onAddFiles}>
                    补充文件
                </button>
                <button
                    type="button"
                    className="danger"
                    disabled={checking}
                    onClick={() => setDeleting(true)}
                >
                    删除
                </button>
            </div>
            {deleting && (
                <ConfirmDialog
                    title={`删除数据集“${dataset.name}”？`}
                    message="图片和标注会从这台电脑上删掉，不能恢复。用它训练出的模型不受影响。"
                    confirmText="删除"
                    onCancel={() => setDeleting(false)}
                    onConfirm={() => {
                        setDeleting(false);
                        void run(async () => {
                            await api.deleteDataset(dataset.name);
                            onDeleted();
                        });
                    }}
                />
            )}
        </aside>
    );
}

interface Props {
    // 任务开始、结束时会变，变了就重新读列表。
    phase: string;
    // 现在不能开始任务的原因，能开始时为 null。
    blocked: string | null;
    runState: RunStateName | null;
}

export function DatasetsView({ phase, blocked, runState }: Props) {
    const [list, setList] = useState<DatasetInfo[] | null>(null);
    const [error, setError] = useState<string | null>(null);
    const [selected, setSelected] = useState<string | null>(null);
    // 正在添加（"new"）或者往哪个数据集里补文件。
    const [adding, setAdding] = useState<DatasetInfo | "new" | null>(null);
    const [annotating, setAnnotating] = useState<string | null>(null); // 正在标哪个数据集
    const [prelabeling, setPrelabeling] = useState<string | null>(null); // 要自动标哪个
    const [loads, setLoads] = useState(0);
    const reload = () => setLoads((n) => n + 1);
    const current = list?.find((d) => d.name === selected);

    useEffect(() => {
        let cancelled = false;
        api.datasets().then(
            (r) => {
                if (cancelled) return;
                setList(r.datasets);
                setError(null);
            },
            (e: unknown) => {
                if (!cancelled) setError(errorText(e));
            },
        );
        return () => {
            cancelled = true;
        };
    }, [phase, loads]);

    return (
        <section className="models-view">
            <header>
                <h2>数据集</h2>
                <button type="button" className="primary" onClick={() => setAdding("new")}>
                    添加数据集
                </button>
            </header>
            {error !== null && (
                <p className="error" role="alert">
                    {error}
                </p>
            )}
            {list === null && error === null && <p className="placeholder">正在读数据集…</p>}
            {list !== null && list.length === 0 && (
                <p className="placeholder" data-testid="no-datasets">
                    还没有数据集。点“添加数据集”，选装着图片的文件夹。
                </p>
            )}
            {list !== null && list.length > 0 && (
                <div className="models-body">
                    <div className="model-list">
                        <table data-testid="datasets">
                            <thead>
                                <tr>
                                    <th>名字</th>
                                    <th>用途</th>
                                    <th>状态</th>
                                    <th>图片</th>
                                    <th>类别</th>
                                    <th>大小</th>
                                    <th>日期</th>
                                </tr>
                            </thead>
                            <tbody>
                                {list.map((d) => {
                                    const classes = (d.summary?.classes ?? []).map((c) => c.name);
                                    return (
                                        <tr
                                            key={d.name}
                                            className={d.name === selected ? "selected" : undefined}
                                            onClick={() => setSelected(d.name)}
                                        >
                                            <td>
                                                <button
                                                    type="button"
                                                    className="model-name"
                                                    aria-pressed={d.name === selected}
                                                >
                                                    {d.name}
                                                </button>
                                            </td>
                                            <td>{DATASET_KIND_TEXT[d.kind]}</td>
                                            <td className={`dataset-${d.state}`}>
                                                {DATASET_STATE_TEXT[d.state]}
                                            </td>
                                            <td>{d.summary?.images ?? "—"}</td>
                                            <td className="model-cut" title={classes.join("、")}>
                                                {classes.join("、") || "—"}
                                            </td>
                                            <td>{sizeText(d.size_bytes)}</td>
                                            <td title={timeText(d.time)}>
                                                {timeText(d.time).slice(0, 10)}
                                            </td>
                                        </tr>
                                    );
                                })}
                            </tbody>
                        </table>
                    </div>
                    {current !== undefined ? (
                        <DatasetPanel
                            key={current.name}
                            dataset={current}
                            blocked={blocked}
                            onAnnotate={() => setAnnotating(current.name)}
                            onPrelabel={() => setPrelabeling(current.name)}
                            onAddFiles={() => setAdding(current)}
                            onDeleted={() => {
                                setSelected(null);
                                reload();
                            }}
                        />
                    ) : (
                        <p className="placeholder model-detail">点一个数据集，在这里看详情。</p>
                    )}
                </div>
            )}
            {annotating !== null && (
                <AnnotatePage
                    dataset={annotating}
                    onClose={() => {
                        setAnnotating(null);
                        reload();
                    }}
                />
            )}
            {prelabeling !== null && (
                <PrelabelDialog
                    dataset={prelabeling}
                    runState={runState}
                    onClose={() => setPrelabeling(null)}
                />
            )}
            {adding !== null && (
                <AddDatasetDialog
                    dataset={adding === "new" ? null : adding}
                    onCancel={() => {
                        setAdding(null);
                        reload();
                    }}
                    onDone={(name) => {
                        setAdding(null);
                        setSelected(name);
                        reload();
                    }}
                />
            )}
        </section>
    );
}
