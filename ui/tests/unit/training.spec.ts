// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0

import { expect, test } from "@playwright/test";
import type { TrainingJob } from "../../src/api/types";
import { durationText, jobFailure, jobModel, jobTitle, progressText } from "../../src/training";

function job(more: Partial<TrainingJob>): TrainingJob {
    return {
        id: 1,
        kind: "train",
        state: "running",
        request: { kind: "train", model: "零件A-第3版" },
        started_by: "eng",
        started_at: "2026-12-24T10:30:00.000+08:00",
        finished_at: null,
        stage: "train",
        progress: {},
        stopping: false,
        error: null,
        result: null,
        ...more,
    };
}

test("任务的名字", () => {
    expect(jobTitle(job({}))).toBe("训练模型“零件A-第3版”");
    const fetch = { kind: "fetch_weights", weights: "dinov2-small" };
    expect(jobTitle(job({ kind: "fetch_weights", request: fetch }))).toBe("下载权重 dinov2-small");
    expect(
        jobTitle(job({ kind: "fetch_weights", request: { ...fetch, upload: "8c1f4be27a905d36" } })),
    ).toBe("导入权重 dinov2-small");
    expect(jobTitle(job({ kind: "check_dataset", request: { dataset: "零件A" } }))).toBe(
        "检查数据集“零件A”",
    );
});

test("进度：知道什么写什么", () => {
    expect(progressText(job({ stage: "prepare" }))).toBe("正在准备");
    expect(progressText(job({ stage: "以后加的" }))).toBe("正在跑");
    expect(progressText(job({ progress: { epoch: 37, epochs: 100, remaining_sec: 1860 } }))).toBe(
        "正在训练，第 37 / 100 轮，还要约 31 分钟",
    );
    expect(progressText(job({ stage: "download", progress: { done_bytes: 5 * 1024 ** 2 } }))).toBe(
        "正在下载，5.0 MB",
    );
    expect(progressText(job({ stopping: true }))).toBe("正在提前结束");
});

test("还要多久", () => {
    expect(durationText(20)).toBe("不到 1 分钟");
    expect(durationText(60)).toBe("约 1 分钟");
    expect(durationText(3590)).toBe("约 1 小时");
    expect(durationText(5400)).toBe("约 1 小时 30 分钟");
});

test("没做成的原因：认识的写怎么办，不认识的照原样", () => {
    expect(jobFailure(job({}))).toBeNull();
    expect(jobFailure(job({ state: "done" }))).toBeNull();
    const failed = (reason: string | undefined) =>
        jobFailure(job({ state: "failed", error: { code: "Internal", reason, message: "boom" } }));
    expect(failed("out_of_memory")).toContain("批大小");
    expect(failed("new_reason")).toBe("没做成：boom");
    expect(failed(undefined)).toBe("没做成：boom");
    expect(jobFailure(job({ state: "interrupted" }))).toContain("重新开始");
});

test("做完以后的模型", () => {
    expect(jobModel(job({ state: "done", result: { model: "零件A-第3版" } }))).toBe("零件A-第3版");
    expect(jobModel(job({ state: "done", result: { weights: "dinov2-small" } }))).toBeNull();
    expect(jobModel(job({}))).toBeNull();
});
