// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 自动标的窗口：英文叫法从哪来、填得对不对。

import { expect, test } from "@playwright/test";
import type { PrelabelRequest, TrainingJob } from "../../src/api/types";
import { lastPrelabel, prelabelProblem, startPhrases } from "../../src/prelabel";

const request = (prompts: PrelabelRequest["prompts"], dataset = "零件A"): PrelabelRequest => ({
    kind: "prelabel",
    dataset,
    prompts,
    threshold: 0.4,
});

const job = (kind: TrainingJob["kind"], body: object) =>
    ({ kind, request: { ...body } }) as unknown as TrainingJob;

test("上次写的接着用，没写过时英文的名字照用", () => {
    const classes = [
        { id: 1, name: "孔", objects: 0 },
        { id: 2, name: "scratch", objects: 0 },
    ];
    expect([...startPhrases(classes, null).values()]).toEqual(["", "scratch"]);
    const last = request([{ class_id: 1, text: "screw hole" }]);
    const jobs = [
        job("prelabel", request([{ class_id: 1, text: "x" }], "零件B")),
        job("check_dataset", { dataset: "零件A" }),
        job("prelabel", last),
        job("prelabel", request([{ class_id: 1, text: "旧的" }])),
    ];
    expect(lastPrelabel(jobs, "零件A")).toEqual(last);
    expect(lastPrelabel(jobs, "零件C")).toBeNull();
    expect([...startPhrases(classes, last).values()]).toEqual(["screw hole", ""]);
});

test("至少写一个，要是英文，最多 20 个", () => {
    expect(prelabelProblem(request([{ class_id: 1, text: "screw hole" }]))).toBeNull();
    expect(prelabelProblem(request([]))).toContain("至少");
    expect(prelabelProblem(request([{ class_id: 1, text: "划痕" }]))).toContain("“划痕”不是英文");
    const many = Array.from({ length: 21 }, (_, i) => ({ class_id: i + 1, text: "hole" }));
    expect(prelabelProblem(request(many))).toContain("20");
});
