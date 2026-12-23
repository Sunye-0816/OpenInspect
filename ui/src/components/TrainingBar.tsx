// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// “模型”页最上面的一条：正在跑的训练任务做到哪了，能取消；做完、没做成的说明结果，点“知道了”收起来。

import { useEffect, useState } from "react";
import { api } from "../api/client";
import { ApiError, describeError } from "../api/errors";
import type { TrainingJob } from "../api/types";
import { jobFailure, jobModel, jobTitle, progressText } from "../training";
import { dismissJob, type LatestJob } from "../trainingJob";
import { ConfirmDialog } from "./ConfirmDialog";
import { ModalDialog } from "./ModalDialog";

const LOG_LINES = 200;
const LOG_REFRESH_MS = 2000;

const errorText = (e: unknown) => (e instanceof ApiError ? describeError(e) : "操作没成功");

function LogDialog({ job, onClose }: { job: TrainingJob; onClose(): void }) {
    const [text, setText] = useState("正在读日志…");
    const running = job.state === "running";
    useEffect(() => {
        let cancelled = false;
        const read = () =>
            api.trainingJobLog(job.id, LOG_LINES).then(
                (log) => {
                    if (!cancelled) setText(log.lines.join("\n") || "日志是空的");
                },
                (e: unknown) => {
                    if (!cancelled) setText(errorText(e));
                },
            );
        void read();
        const timer = running ? setInterval(() => void read(), LOG_REFRESH_MS) : undefined;
        return () => {
            cancelled = true;
            clearInterval(timer);
        };
    }, [job.id, running]);
    return (
        <ModalDialog title={`日志：${jobTitle(job)}`} className="job-log" onCancel={onClose}>
            <pre data-testid="job-log" tabIndex={0}>
                {text}
            </pre>
            <div className="actions">
                <button type="button" onClick={onClose}>
                    关闭
                </button>
            </div>
        </ModalDialog>
    );
}

interface Props {
    latest: LatestJob;
    canEdit: boolean;
    onOpenModel(name: string): void;
}

export function TrainingBar({ latest, canEdit, onOpenModel }: Props) {
    const { job, watched, dismissed } = latest;
    const [confirming, setConfirming] = useState(false);
    const [cancelling, setCancelling] = useState(false);
    const [showLog, setShowLog] = useState(false);
    const [error, setError] = useState<string | null>(null);
    const id = job?.id;
    useEffect(() => {
        setConfirming(false);
        setCancelling(false);
        setShowLog(false);
        setError(null);
    }, [id]);

    if (job === null || dismissed || job.state === "cancelled") return null;
    if (job.state === "done" && !watched) return null;

    async function cancel(job: TrainingJob) {
        setConfirming(false);
        setCancelling(true);
        setError(null);
        try {
            await api.cancelTrainingJob(job.id);
        } catch (e) {
            setError(errorText(e));
        } finally {
            setCancelling(false);
        }
    }

    const running = job.state === "running";
    const failure = jobFailure(job);
    const model = jobModel(job);
    return (
        <section
            className={`training-bar ${failure !== null ? "failed" : ""}`}
            aria-label="训练任务"
            data-testid="training-bar"
        >
            <div className="training-text">
                <strong>{jobTitle(job)}</strong>
                <span>
                    {running
                        ? cancelling
                            ? "正在取消"
                            : progressText(job)
                        : (failure ?? "做完了")}
                </span>
            </div>
            {running && <progress value={job.progress?.fraction} aria-label="任务进度" />}
            {error !== null && (
                <span className="error" role="alert">
                    {error}
                </span>
            )}
            {model !== null && (
                <button type="button" onClick={() => onOpenModel(model)}>
                    看模型
                </button>
            )}
            {canEdit && (running || failure !== null) && (
                <button type="button" onClick={() => setShowLog(true)}>
                    看日志
                </button>
            )}
            {canEdit && running && (
                <button type="button" disabled={cancelling} onClick={() => setConfirming(true)}>
                    取消任务
                </button>
            )}
            {!running && (
                <button type="button" onClick={dismissJob}>
                    知道了
                </button>
            )}
            {confirming && running && (
                <ConfirmDialog
                    title="取消这个任务？"
                    message={`${jobTitle(job)}：已经做的都不留，要用时得从头再来。`}
                    confirmText="取消任务"
                    onCancel={() => setConfirming(false)}
                    onConfirm={() => void cancel(job)}
                />
            )}
            {showLog && <LogDialog job={job} onClose={() => setShowLog(false)} />}
        </section>
    );
}
