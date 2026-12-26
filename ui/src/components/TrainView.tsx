// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 训练：左边是以前的训练，右边是选中的那次：做到哪了、每轮的损失和准确度、日志，能提前结束；做完了能看
// 模型，没做成的能改了参数再来。

import { useEffect, useState } from "react";
import { api } from "../api/client";
import { ApiError, describeError } from "../api/errors";
import type { RunStateName, TrainingEnvironment, TrainingJob, TrainRequest } from "../api/types";
import { taskText } from "../models";
import { timeText } from "../text";
import {
    curve,
    DEFAULT_OPTIONS,
    elapsedText,
    isDFine,
    isPatchCore,
    jobFailure,
    jobModel,
    JOB_STATE_TEXT,
    progressText,
    variantText,
} from "../training";
import { type LatestJob, updateJob } from "../trainingJob";
import { ConfirmDialog } from "./ConfirmDialog";
import { JobLog } from "./JobLog";
import { TrainDialog } from "./TrainDialog";
import { TrainingCurve } from "./TrainingCurve";

const KEPT_JOBS = 100; // 服务最多留这么多
const LOG_LINES = 40;

const errorText = (e: unknown) => (e instanceof ApiError ? describeError(e) : "操作没成功");

// 开始时服务检查过、填好了默认值，所以照这个样子读。
const requestOf = (job: TrainingJob) => job.request as unknown as TrainRequest;

interface PanelProps {
    job: TrainingJob;
    blocked: string | null;
    onOpenModel(name: string): void;
    onAgain(request: TrainRequest): void;
}

function TrainPanel({ job, blocked, onOpenModel, onAgain }: PanelProps) {
    const [full, setFull] = useState<TrainingJob | null>(null);
    const [stopping, setStopping] = useState(false); // 正在问要不要提前结束
    const [error, setError] = useState<string | null>(null);
    const running = job.state === "running";
    const failure = jobFailure(job);
    const model = jobModel(job);
    const request = requestOf(job);
    const { epochs, max_steps, size, batch_size } = { ...DEFAULT_OPTIONS, ...request.options };
    const anomaly = request.task === "anomaly";
    const patchcore = anomaly && isPatchCore(request.variant);
    const [unit, total] = anomaly ? (["步", max_steps] as const) : (["轮", epochs] as const);

    // 每跑完一轮（缺陷检测是 1%）、换了一步时重新读，拿曲线上的点。
    const done = job.progress?.epoch ?? Math.floor((job.progress?.fraction ?? 0) * 100);
    const step = `${job.state} ${job.stage} ${done}`;
    useEffect(() => {
        let cancelled = false;
        api.trainingJob(job.id).then(
            (r) => {
                if (!cancelled) setFull(r.job);
            },
            (e: unknown) => {
                if (!cancelled) setError(errorText(e));
            },
        );
        return () => {
            cancelled = true;
        };
    }, [job.id, step]);

    async function stop() {
        setStopping(false);
        setError(null);
        try {
            updateJob((await api.stopTrainingJob(job.id)).job);
        } catch (e) {
            setError(errorText(e));
        }
    }

    return (
        <aside className="model-detail" aria-label="训练详情" data-testid="train-detail">
            <h3>{request.model}</h3>
            {running && (
                <>
                    <p data-testid="train-progress">{progressText(job)}</p>
                    <progress value={job.progress?.fraction} aria-label="训练进度" />
                </>
            )}
            {failure !== null && <p className="error">{failure}</p>}
            <dl className="facts">
                <dt>数据集</dt>
                <dd>{request.dataset}</dd>
                <dt>模型</dt>
                <dd>
                    {taskText(request.task)}，{variantText(request.task, request.variant)}
                </dd>
                <dt>从哪开始</dt>
                <dd>
                    {request.init !== undefined && "model" in request.init
                        ? request.init.model
                        : isDFine(request.variant)
                          ? "COCO 权重"
                          : "DINOv2"}
                </dd>
                <dt>参数</dt>
                <dd>
                    {patchcore
                        ? `输入 ${size} × ${size}，批大小 ${batch_size}`
                        : `${total} ${unit}，批大小 ${batch_size}`}
                </dd>
                <dt>{running ? "已经跑了" : "用时"}</dt>
                <dd>{elapsedText(job, Date.now())}</dd>
            </dl>
            {error !== null && (
                <p className="error" role="alert">
                    {error}
                </p>
            )}
            <div className="actions">
                {running && !anomaly && !job.stopping && job.stage === "train" && (
                    <button type="button" onClick={() => setStopping(true)}>
                        提前结束
                    </button>
                )}
                {model !== null && (
                    <button type="button" className="primary" onClick={() => onOpenModel(model)}>
                        看模型
                    </button>
                )}
                {!running && (
                    <button
                        type="button"
                        disabled={blocked !== null}
                        title={blocked ?? undefined}
                        onClick={() => onAgain(request)}
                    >
                        改参数再训练
                    </button>
                )}
            </div>
            <TrainingCurve
                title="准确度（AP50，越高越好）"
                points={curve(full, "val_ap50")}
                unit={unit}
                lastX={total}
                max={1}
                markBest
            />
            <TrainingCurve
                title="损失（越低越好）"
                points={curve(full, "loss")}
                unit={unit}
                lastX={total}
            />
            <h4>日志</h4>
            <JobLog job={job} lines={LOG_LINES} />
            {stopping && (
                <ConfirmDialog
                    title="提前结束训练？"
                    message="用目前最好的一轮出模型，剩下的不练了。"
                    confirmText="提前结束"
                    onCancel={() => setStopping(false)}
                    onConfirm={() => void stop()}
                />
            )}
        </aside>
    );
}

interface Props {
    env: TrainingEnvironment;
    latest: LatestJob;
    runState: RunStateName | null;
    // 任务开始、结束时会变，变了就重新读列表。
    phase: string;
    // 现在不能开始任务的原因，能开始时为 null。
    blocked: string | null;
    onOpenModel(name: string): void;
}

export function TrainView({ env, latest, runState, phase, blocked, onOpenModel }: Props) {
    const [list, setList] = useState<TrainingJob[] | null>(null);
    const [error, setError] = useState<string | null>(null);
    const [selected, setSelected] = useState<number | null>(null);
    // 正在填参数：从头填（"new"），或者照以前的改。
    const [filling, setFilling] = useState<TrainRequest | "new" | null>(null);

    useEffect(() => {
        let cancelled = false;
        api.trainingJobs(KEPT_JOBS).then(
            (r) => {
                if (cancelled) return;
                setList(r.jobs.filter((j) => j.kind === "train"));
                setError(null);
            },
            (e: unknown) => {
                if (!cancelled) setError(errorText(e));
            },
        );
        return () => {
            cancelled = true;
        };
    }, [phase]);

    // 正在跑的以推送的为准。
    const jobs = (list ?? []).map((j) => (j.id === latest.job?.id ? latest.job : j));
    const current = jobs.find((j) => j.id === selected) ?? jobs[0];
    return (
        <section className="models-view">
            <header>
                <h2>训练</h2>
                <button
                    type="button"
                    className="primary"
                    disabled={blocked !== null}
                    title={blocked ?? undefined}
                    onClick={() => setFilling("new")}
                >
                    开始训练
                </button>
            </header>
            {error !== null && (
                <p className="error" role="alert">
                    {error}
                </p>
            )}
            {list === null && error === null && <p className="placeholder">正在读训练记录…</p>}
            {list !== null && jobs.length === 0 && (
                <p className="placeholder" data-testid="no-training">
                    还没训练过。先在“数据集”里添加图片，再点“开始训练”。
                </p>
            )}
            {current !== undefined && (
                <div className="models-body">
                    <div className="model-list">
                        <table data-testid="trainings">
                            <thead>
                                <tr>
                                    <th>模型</th>
                                    <th>数据集</th>
                                    <th>尺寸</th>
                                    <th>状态</th>
                                    <th>谁</th>
                                    <th>开始</th>
                                </tr>
                            </thead>
                            <tbody>
                                {jobs.map((j) => (
                                    <tr
                                        key={j.id}
                                        className={j === current ? "selected" : undefined}
                                        onClick={() => setSelected(j.id)}
                                    >
                                        <td>
                                            <button
                                                type="button"
                                                className="model-name"
                                                aria-pressed={j === current}
                                            >
                                                {requestOf(j).model}
                                            </button>
                                        </td>
                                        <td>{requestOf(j).dataset}</td>
                                        <td>
                                            {variantText(requestOf(j).task, requestOf(j).variant)}
                                        </td>
                                        <td>{JOB_STATE_TEXT[j.state]}</td>
                                        <td>{j.started_by}</td>
                                        <td>{timeText(j.started_at).slice(0, 16)}</td>
                                    </tr>
                                ))}
                            </tbody>
                        </table>
                    </div>
                    <TrainPanel
                        key={current.id}
                        job={current}
                        blocked={blocked}
                        onOpenModel={onOpenModel}
                        onAgain={setFilling}
                    />
                </div>
            )}
            {filling !== null && (
                <TrainDialog
                    env={env}
                    runState={runState}
                    from={filling === "new" ? null : filling}
                    onCancel={() => setFilling(null)}
                    onStarted={(id) => {
                        setFilling(null);
                        setSelected(id);
                    }}
                />
            )}
        </section>
    );
}
