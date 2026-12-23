// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 模型库用的纯函数：选来导入的文件哪个是哪个、名字能不能用、训练报告里界面要显示的几项。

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

// 名字不能用的原因（接在“名字”后面念），能用时为 null。规则同服务（接口文档 3.17），Windows 的保留名由服务查。
export function modelNameError(name: string): string | null {
    if (name === "") return "还没填";
    if ([...name].length > 64) return "最多 64 个字";
    if (new TextEncoder().encode(name).length > 200) return "太长";
    for (const c of name) {
        const code = c.codePointAt(0) ?? 0;
        if (code < 0x20 || (code >= 0x7f && code < 0xa0)) return "不能有控制字符";
        if ('\\/:*?"<>|'.includes(c)) return '不能有 \\ / : * ? " < > |';
    }
    if (/^[. ]|[. ]$/.test(name)) return "不能用点或空格开头、结尾";
    return null;
}

// ---------------------------------------------------------------------------
// 导入
// ---------------------------------------------------------------------------

export type ModelFileName = "model.onnx" | "model.json" | "train_report.json";

export interface PickedFile {
    name: string;
    size: number;
    // .json 文件解析后的内容；别的文件、不是合法的 JSON 时为 undefined。
    json?: unknown;
}

export interface PickedModel<F extends PickedFile> {
    files: Map<ModelFileName, F>;
    // 默认的模型名：model.json 里的 name。
    name: string;
    // 不能导入的原因，能导入时为 null。
    problem: string | null;
}

export const MAX_UPLOAD_BYTES = 2 * 1024 ** 3;

// 一起选的几个文件哪个是哪个：.onnx 是模型，JSON 看内容。浏览器下载重名文件会改成 “model (1).json”，
// 所以不看文件名。
export function sortPickedFiles<F extends PickedFile>(picked: readonly F[]): PickedModel<F> {
    const files = new Map<ModelFileName, F>();
    let name = "";
    const fail = (problem: string): PickedModel<F> => ({ files, name, problem });
    for (const file of picked) {
        let kind: ModelFileName;
        if (/\.onnx$/i.test(file.name)) {
            kind = "model.onnx";
        } else if (!/\.json$/i.test(file.name)) {
            return fail(`用不着 ${file.name}，只要 model.onnx、model.json 和 train_report.json`);
        } else if (!isRecord(file.json)) {
            return fail(`${file.name} 不是合法的 JSON 文件`);
        } else if ("task" in file.json && "architecture" in file.json) {
            kind = "model.json";
            if (typeof file.json.name === "string") name = file.json.name;
        } else {
            kind = "train_report.json";
        }
        if (files.has(kind)) return fail(`选了两个 ${kind}，一次只能导入一个模型`);
        if (file.size === 0) return fail(`${file.name} 是空的`);
        if (file.size > MAX_UPLOAD_BYTES) return fail(`${file.name} 超过 2 GB`);
        files.set(kind, file);
    }
    const missing = (["model.onnx", "model.json"] as const).filter((f) => !files.has(f));
    if (missing.length > 0) return fail(`还缺 ${missing.join("、")}`);
    return { files, name, problem: null };
}

// ---------------------------------------------------------------------------
// 训练报告
// ---------------------------------------------------------------------------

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
