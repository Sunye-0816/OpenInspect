// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 模型库用的纯函数：选来导入的文件哪个是哪个、名字能不能用、流程里的路径指着哪个模型、训练报告里
// 界面要显示的几项。

import type { ModelInfo, OperatorInfo, ParamInfo } from "./api/types";

type Json = Record<string, unknown>;

function isRecord(v: unknown): v is Json {
    return typeof v === "object" && v !== null && !Array.isArray(v);
}

export const TASK_TEXT: Record<string, string> = {
    detect: "检测",
    segment: "分割",
    anomaly: "缺陷检测",
    classify: "分类",
    text_detect: "找文字行",
    text_recognize: "认字",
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
// 流程里选模型
// ---------------------------------------------------------------------------

// 读文字（read.ocr）要两个模型，参数名对应的任务。
const TEXT_MODEL_TASKS: Record<string, string> = {
    det_model_path: "text_detect",
    rec_model_path: "text_recognize",
};

// 算子的这个参数选哪种任务的模型；不是选模型的参数时为 null。读文字的看参数名，别的算子名的第一段就是任务
// （detect.rf_detr、segment.rf_detr、anomaly.dinomaly）。
export function modelTaskOf(op: string, param: ParamInfo): string | null {
    const layer = op.split(".")[0] ?? "";
    if (layer === "read") return TEXT_MODEL_TASKS[param.name] ?? null;
    return param.name === "model_path" && layer in TASK_TEXT ? layer : null;
}

// 模型的建议阈值，显示和填进参数都用它，保留 4 位小数：报告里是单精度数算出来的，原样是一长串
// （0.4300000071525574）。建议值取在两段分数的正中间，差不到 0.00005 没有影响。小得成了 0 的用原值：缺陷检测的阈值不能是 0。
export function suggestedThreshold(model: ModelInfo): number | null {
    const raw = model.suggested_threshold;
    return raw === null ? null : Number(raw.toFixed(4)) || raw;
}

// 建议阈值填到哪个参数。
export function thresholdParam(info: OperatorInfo): ParamInfo | null {
    return info.params.find((p) => p.name === "score_threshold" || p.name === "threshold") ?? null;
}

interface ParsedPath {
    root: string; // "/"、"D:/"、"//server/share/"；相对路径为空
    parts: string[];
}

function parsePath(path: string): ParsedPath {
    const p = path.replaceAll("\\", "/");
    const root = /^(?:[A-Za-z]:\/|\/\/[^/]+\/[^/]+(?:\/|$)|\/)/.exec(p)?.[0] ?? "";
    const parts: string[] = [];
    for (const part of p.slice(root.length).split("/")) {
        if (part === "" || part === ".") continue;
        if (part === ".." && parts.length > 0 && parts.at(-1) !== "..") parts.pop();
        else if (part !== ".." || root === "") parts.push(part);
    }
    return { root: root === "" || root.endsWith("/") ? root : root + "/", parts };
}

// 有盘符的是 Windows，路径不分大小写。
function samePart(a: string, b: string, windows: boolean): boolean {
    return windows ? a.toLowerCase() === b.toLowerCase() : a === b;
}

// 从目录 dir 到文件 to 的相对路径；不在一个盘上时照原样给绝对路径。都是绝对路径。
export function relativePath(dir: string, to: string): string {
    const from = parsePath(dir);
    const target = parsePath(to);
    const windows = target.root !== "/";
    if (!samePart(from.root, target.root, windows)) return to;
    let same = 0;
    while (
        same < from.parts.length &&
        same < target.parts.length - 1 &&
        samePart(from.parts[same] ?? "", target.parts[same] ?? "", windows)
    ) {
        same++;
    }
    return [...from.parts.slice(same).map(() => ".."), ...target.parts.slice(same)].join("/");
}

export function parentDir(path: string): string {
    return path.replaceAll("\\", "/").replace(/\/[^/]*$/, "");
}

// 流程里写的路径（相对路径按流程文件所在的目录 dir 算）指着模型库、字模库里的哪一个，没有时为 undefined。
export function fileAt<T extends { path: string }>(
    files: readonly T[],
    dir: string,
    value: unknown,
): T | undefined {
    if (typeof value !== "string" || value === "") return undefined;
    const own = parsePath(value);
    const full = own.root === "" ? parsePath(`${dir}/${value}`) : own;
    return files.find((f) => {
        const path = parsePath(f.path);
        const windows = path.root !== "/";
        return (
            samePart(path.root, full.root, windows) &&
            path.parts.length === full.parts.length &&
            path.parts.every((part, i) => samePart(part, full.parts[i] ?? "", windows))
        );
    });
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

export interface AnomalyResult {
    good: number; // 验证用的良品图有几张
    goodMax: number; // 良品图里最高的分数
    // 没有缺陷图时为 null
    defects: {
        count: number;
        min: number; // 缺陷图里最低的分数
        missed: number; // 阈值取 0.5 时漏掉几张
        falseAlarms: number;
    } | null;
    samples: { image: string; defect: boolean; score: number }[];
}

// 缺陷检测的训练报告（oi_tools.train_dinomaly 写的）里在验证图上的结果。不是这种报告时为 null。
export function anomalyResult(report: unknown): AnomalyResult | null {
    if (!isRecord(report) || !Array.isArray(report.validation_samples)) return null;
    const samples = report.validation_samples.flatMap((row: unknown) =>
        isRecord(row) && typeof row.filename === "string" && typeof row.score === "number"
            ? [{ image: row.filename, defect: row.label === "defect", score: row.score }]
            : [],
    );
    const good = samples.filter((s) => !s.defect).map((s) => s.score);
    const defect = samples.filter((s) => s.defect).map((s) => s.score);
    if (good.length === 0) return null;
    return {
        good: good.length,
        goodMax: Math.max(...good),
        defects:
            defect.length === 0
                ? null
                : {
                      count: defect.length,
                      min: Math.min(...defect),
                      missed: defect.filter((s) => s <= 0.5).length,
                      falseAlarms: good.filter((s) => s > 0.5).length,
                  },
        samples: samples.sort((a, b) => b.score - a.score),
    };
}

export interface ProblemImage {
    image: string;
    missed: string[]; // 漏掉的目标的类别，一个目标一个
    falseAlarms: string[];
    // 在界面里训练的才有：在哪个数据集里、哪张图，能打开它的标注。
    place: { dataset: string; path: string } | null;
}

// 验证图里漏检、误报了的图，按报告里的顺序。
export function problemImages(report: unknown): ProblemImage[] {
    if (!isRecord(report) || !Array.isArray(report.problem_images)) return [];
    const names = (v: unknown) =>
        Array.isArray(v) ? v.filter((n): n is string => typeof n === "string") : [];
    const dataset = report.val_dataset;
    const place = (path: unknown) =>
        typeof dataset === "string" && typeof path === "string" ? { dataset, path } : null;
    return report.problem_images.flatMap((row: unknown): ProblemImage[] =>
        isRecord(row) && typeof row.image === "string"
            ? [
                  {
                      image: row.image,
                      missed: names(row.missed),
                      falseAlarms: names(row.false_alarms),
                      place: place(row.path),
                  },
              ]
            : [],
    );
}

// “漏 2 个划痕、1 个压伤”这样数出来。
export function countText(names: readonly string[]): string {
    const counts = new Map<string, number>();
    for (const n of names) counts.set(n, (counts.get(n) ?? 0) + 1);
    return [...counts].map(([n, count]) => `${count} 个${n}`).join("、");
}
