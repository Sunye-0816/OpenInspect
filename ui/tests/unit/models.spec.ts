// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0

import { expect, test } from "@playwright/test";
import type { ModelInfo } from "../../src/api/types";
import {
    anomalyResult,
    classResults,
    countText,
    problemImages,
    MAX_UPLOAD_BYTES,
    modelNameError,
    type PickedFile,
    sizeText,
    sortPickedFiles,
    suggestedThreshold,
} from "../../src/models";

const META = { name: "孔-第3版", task: "detect", architecture: "rf-detr-nano" };
const onnx: PickedFile = { name: "model.onnx", size: 100 };
const meta: PickedFile = { name: "model.json", size: 10, json: META };
const report: PickedFile = { name: "train_report.json", size: 10, json: { classes: [] } };

test("选来导入的文件：JSON 看内容认，不看文件名，默认用 model.json 里的名字", () => {
    const first = { ...report, name: "孔.json" };
    const second = { ...meta, name: "model (1).json" };
    const model = sortPickedFiles([first, { ...onnx, name: "孔.model.ONNX" }, second]);
    expect(model.problem).toBeNull();
    expect(model.name).toBe("孔-第3版");
    expect(model.files.get("train_report.json")).toBe(first);
    expect(model.files.get("model.json")).toBe(second);
    expect(model.files.get("model.onnx")?.name).toBe("孔.model.ONNX");
    // 没有训练报告也行。
    expect(sortPickedFiles([onnx, meta]).problem).toBeNull();
});

test("选来导入的文件：缺文件、多文件、不对的文件说明原因", () => {
    const problem = (...files: PickedFile[]) => sortPickedFiles(files).problem;
    expect(problem(onnx)).toBe("还缺 model.json");
    expect(problem(report)).toBe("还缺 model.onnx、model.json");
    expect(problem(onnx, meta, { ...meta, name: "b.json" })).toContain("两个 model.json");
    expect(problem(onnx, { ...meta, json: undefined })).toBe("model.json 不是合法的 JSON 文件");
    expect(problem(onnx, { ...meta, json: [1] })).toBe("model.json 不是合法的 JSON 文件");
    expect(problem({ name: "checkpoint.pth", size: 1 }, meta)).toContain("用不着 checkpoint.pth");
    expect(problem({ ...onnx, size: 0 }, meta)).toBe("model.onnx 是空的");
    expect(problem({ ...onnx, size: MAX_UPLOAD_BYTES + 1 }, meta)).toBe("model.onnx 超过 2 GB");
});

test("建议阈值：保留 4 位小数，不会变成 0", () => {
    const suggested = (value: number | null) =>
        suggestedThreshold({ suggested_threshold: value } as ModelInfo);
    expect(suggested(null)).toBeNull();
    expect(suggested(0.4300000071525574)).toBe(0.43);
    expect(suggested(0.6043927669525146)).toBe(0.6044);
    expect(suggested(0.99999)).toBe(1);
    expect(suggested(0.000001)).toBe(0.000001);
});

test("模型的名字：规则同服务", () => {
    for (const good of ["零件A-第3版", "a b", "字".repeat(64), "v1.2"]) {
        expect(modelNameError(good), good).toBeNull();
    }
    for (const bad of [
        "",
        "字".repeat(65),
        "🙂".repeat(51),
        "a/b",
        "a\\b",
        "a:b",
        "a\nb",
        "a\u0085",
    ]) {
        expect(modelNameError(bad), JSON.stringify(bad)).not.toBeNull();
    }
    for (const bad of [" a", "a ", ".a", "a.", "..", "."]) {
        expect(modelNameError(bad), JSON.stringify(bad)).not.toBeNull();
    }
});

test("训练报告里每个类别一行；没有、格式不对时为空", () => {
    const row = { class: "孔", objects: 40, found: 38, missed: 2, false_alarms: 1, ap50: 0.96 };
    expect(classResults({ classes: [row, { class: "坏" }, 3] })).toEqual([
        { name: "孔", objects: 40, missed: 2, falseAlarms: 1 },
    ]);
    expect(classResults(null)).toEqual([]);
    expect(classResults({ metrics: {} })).toEqual([]);
});

test("文件大小", () => {
    expect(sizeText(1)).toBe("1 KB");
    expect(sizeText(113246208)).toBe("108.0 MB");
    expect(sizeText(1.5 * 1024 ** 3)).toBe("1.50 GB");
});

test("报告里漏检、误报的图；没有、格式不对时为空", () => {
    const report = {
        problem_images: [
            { image: "a.png", missed: ["孔", "孔", "异物"], false_alarms: [] },
            { image: "b.png", missed: 3 },
            { missed: ["孔"] },
        ],
    };
    const rows = problemImages(report);
    expect(rows).toEqual([
        { image: "a.png", missed: ["孔", "孔", "异物"], falseAlarms: [], place: null },
        { image: "b.png", missed: [], falseAlarms: [], place: null },
    ]);
    const located = {
        val_dataset: "零件A",
        problem_images: [{ image: "a.png", path: "图/a.png" }],
    };
    expect(problemImages(located)[0]?.place).toEqual({ dataset: "零件A", path: "图/a.png" });
    expect(countText(rows[0]?.missed ?? [])).toBe("2 个孔、1 个异物");
    expect(problemImages(null)).toEqual([]);
    expect(problemImages({ classes: [] })).toEqual([]);
});

test("缺陷检测的结果：有没有缺陷图、漏了几张；不是这种报告时为空", () => {
    const sample = (filename: string, label: string, score: number) => ({ filename, label, score });
    const good = [sample("1.png", "good", 0.2), sample("2.png", "good", 0.61)];
    const defect = [sample("9.png", "defect", 0.5), sample("8.png", "defect", 0.9)];
    const result = anomalyResult({ validation_samples: [...good, ...defect, { filename: 3 }] });
    expect(result).toMatchObject({
        good: 2,
        goodMax: 0.61,
        defects: { count: 2, min: 0.5, missed: 1, falseAlarms: 1 },
    });
    expect(result?.samples.map((s) => s.image)).toEqual(["8.png", "2.png", "9.png", "1.png"]);
    expect(anomalyResult({ validation_samples: good })?.defects).toBeNull();
    expect(anomalyResult({ classes: [] })).toBeNull();
    expect(anomalyResult({ validation_samples: [] })).toBeNull();
});
