// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 自动标的窗口用的：每个类别的英文叫法从哪来、填得对不对。

import type { LabelClass, PrelabelRequest, TrainingJob } from "./api/types";

const ENGLISH = /^[\x20-\x7e]+$/;

// 这个数据集最近一次自动标的请求；jobs 是新的在前。
export function lastPrelabel(jobs: readonly TrainingJob[], dataset: string) {
    const job = jobs.find((j) => j.kind === "prelabel" && j.request["dataset"] === dataset);
    return job === undefined ? null : (job.request as unknown as PrelabelRequest);
}

// 一开始填什么：上次写的，没写过时名字本来就是英文的照用。
export function startPhrases(
    classes: readonly LabelClass[],
    last: PrelabelRequest | null,
): Map<number, string> {
    return new Map(
        classes.map(({ id, name }) => {
            if (last === null) return [id, ENGLISH.test(name) ? name : ""];
            return [id, last.prompts.find((p) => p.class_id === id)?.text ?? ""];
        }),
    );
}

// 哪里不对，都对时为 null。
export function prelabelProblem({ prompts }: PrelabelRequest): string | null {
    if (prompts.length === 0) return "至少给一个类别写上英文的叫法";
    if (prompts.length > 20) return "一次最多标 20 个类别，把别的先空着";
    const wrong = prompts.find((p) => !ENGLISH.test(p.text));
    return wrong === undefined ? null : `“${wrong.text}”不是英文，它只认英文`;
}
