// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 模型库用的纯函数：说法、大小、训练报告里界面要显示的几项。

import type { ModelInfo } from "./api/types";

type Json = Record<string, unknown>;

function isRecord(v: unknown): v is Json {
    return typeof v === "object" && v !== null && !Array.isArray(v);
}

export const TASK_TEXT: Record<string, string> = {
    detect: "检测",
    segment: "分割",
    anomaly: "缺陷检测",
    classify: "分类",
};

export function taskText(task: string | undefined): string {
    return task === undefined ? "—" : (TASK_TEXT[task] ?? task);
}

export function sizeText(bytes: number): string {
    if (bytes < 1024 * 1024) return `${Math.max(1, Math.round(bytes / 1024))} KB`;
    if (bytes < 1024 ** 3) return `${(bytes / 1024 ** 2).toFixed(1)} MB`;
    return `${(bytes / 1024 ** 3).toFixed(2)} GB`;
}

// 按模型输出的类别槽位排列，空的是不用的槽位。
export function classNames(model: ModelInfo): string[] {
    return (model.meta?.classes ?? []).filter((c) => c !== "");
}

// 模型用不了的原因；能用时为 null。
export function problemText(model: ModelInfo): string | null {
    if (model.problem === null) return null;
    if (model.problem.code === "missing_file") {
        return `目录里缺文件（${model.problem.message}）`;
    }
    return `model.json 不对（${model.problem.message}）`;
}

export interface ClassResult {
    name: string;
    objects: number;
    missed: number;
    falseAlarms: number;
}

// 检测、分割的训练报告（oi_tools.train_rfdetr 写的）里每个类别一行。没有这一项、格式不对时为空。
export function classResults(report: unknown): ClassResult[] {
    if (!isRecord(report) || !Array.isArray(report.classes)) return [];
    return report.classes.flatMap((row: unknown): ClassResult[] => {
        if (!isRecord(row) || typeof row.class !== "string") return [];
        const { objects, missed, false_alarms: falseAlarms } = row;
        if (
            typeof objects !== "number" ||
            typeof missed !== "number" ||
            typeof falseAlarms !== "number"
        ) {
            return [];
        }
        return [{ name: row.class, objects, missed, falseAlarms }];
    });
}
