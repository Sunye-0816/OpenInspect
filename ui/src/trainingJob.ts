// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 最近一个训练任务：同一时间只跑一个，所以只记最新的。靠 training_job 推送更新，打开“模型”页、重新连上时
// 用 HTTP 读一次。

import { useSyncExternalStore } from "react";
import { api } from "./api/client";
import type { TrainingJob } from "./api/types";

export interface LatestJob {
    job: TrainingJob | null;
    // 这个页面开着的时候看到它在跑：做完了要说一声。
    watched: boolean;
    // 用户点过“知道了”。
    dismissed: boolean;
    // 重新连上一次加一：断开的时候别的也可能变了，跟着重新读。
    connections: number;
}

// 收起来的是哪个任务，记在浏览器里：昨天没做成的，今天打开不再提。编号会从头来，所以带上时间。
const DISMISSED_KEY = "openinspect.training.dismissed";
const jobKey = (job: TrainingJob) => `${job.id} ${job.started_at}`;

function isDismissed(job: TrainingJob): boolean {
    try {
        return localStorage.getItem(DISMISSED_KEY) === jobKey(job);
    } catch {
        return false;
    }
}

let latest: LatestJob = { job: null, watched: false, dismissed: false, connections: 0 };
let version = 0; // 每次更新加一，免得晚到的 HTTP 回复盖掉推送
const listeners = new Set<() => void>();

function set(next: LatestJob): void {
    version++;
    latest = next;
    for (const listener of listeners) listener();
}

// 收到推送、刚开始了一个任务。
export function updateJob(job: TrainingJob): void {
    const same = latest.job?.id === job.id;
    if (latest.job !== null && job.id < latest.job.id) return;
    if (same && job.state === "running" && latest.job?.state !== "running") {
        // 很快就做完了，开始任务的回复比推送晚到。
        if (!latest.watched) set({ ...latest, watched: true });
        return;
    }
    set({
        ...latest,
        job,
        watched: job.state === "running" || (same && latest.watched),
        dismissed: same ? latest.dismissed : isDismissed(job),
    });
}

export function dismissJob(): void {
    if (latest.job === null) return;
    try {
        localStorage.setItem(DISMISSED_KEY, jobKey(latest.job));
    } catch {
        // 存不了就只在这个页面里收起来。
    }
    set({ ...latest, dismissed: true });
}

function refresh(): void {
    const asked = version;
    api.trainingJobs(1).then(
        ({ jobs }) => {
            const job = jobs[0];
            if (asked !== version || job === undefined) return;
            // 换过训练目录时编号会从头来，以服务为准。
            if (latest.job !== null && job.id < latest.job.id) set({ ...latest, job: null });
            updateJob(job);
        },
        () => undefined, // 连不上时由重新连上再读
    );
}

// App 收到 welcome 时调用。没人看的时候不读。
export function trainingReconnected(): void {
    if (listeners.size === 0) return;
    set({ ...latest, connections: latest.connections + 1 });
    refresh();
}

function subscribe(listener: () => void): () => void {
    if (listeners.size === 0) refresh();
    listeners.add(listener);
    return () => listeners.delete(listener);
}

export function useLatestJob(): LatestJob {
    return useSyncExternalStore(subscribe, () => latest);
}

// 任务开始、结束时会变，进度变了不变：列表按它重新读。
export function jobPhase({ job, connections }: LatestJob): string {
    return `${connections} ${job?.id ?? 0} ${job?.state ?? ""}`;
}
