// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 流程里选模型：绝对路径换成相对流程文件所在目录的路径，流程里的路径认出是哪个模型。

import { expect, test } from "@playwright/test";
import type { ModelInfo, OperatorInfo, ParamInfo } from "../../src/api/types";
import { fileAt, modelTaskOf, parentDir, relativePath, thresholdParam } from "../../src/models";

function model(path: string): ModelInfo {
    return {
        name: parentDir(path).split("/").at(-1) ?? "",
        path,
        meta: null,
        problem: null,
        evaluation_only: false,
        suggested_threshold: null,
        can_continue: false,
        size_bytes: 1,
        time: "2026-12-24T12:30:00.000+08:00",
        used_by: [],
    };
}

function param(name: string): ParamInfo {
    return {
        name,
        label: "",
        description: "",
        type: "std::string",
        default: "",
        unit: "",
        choices: [],
        advanced: false,
    };
}

test("相对路径：Windows 和 Linux，同目录、上一层、不在一个盘", () => {
    const to = "D:/OI/models/孔/model.onnx";
    expect(relativePath("D:/OI", to)).toBe("models/孔/model.onnx");
    expect(relativePath("d:\\oi\\flows\\一号线", to)).toBe("../../models/孔/model.onnx");
    expect(relativePath("D:/OI/models/孔", to)).toBe("model.onnx");
    expect(relativePath("C:/OI", to)).toBe(to);
    expect(relativePath("//nas/oi/flows", "//nas/oi/models/a/model.onnx")).toBe(
        "../models/a/model.onnx",
    );
    expect(relativePath("/srv/oi/flows", "/srv/oi/models/a/model.onnx")).toBe(
        "../models/a/model.onnx",
    );
    // Linux 上分大小写。
    expect(relativePath("/srv/OI", "/srv/oi/m/model.onnx")).toBe("../oi/m/model.onnx");
});

test("流程里的路径指着哪个模型", () => {
    const hole = model("D:/OI/models/孔/model.onnx");
    const scratch = model("D:/OI/models/划痕/model.onnx");
    const models = [hole, scratch];
    const dir = "D:/OI/flows";
    expect(fileAt(models, dir, "../models/划痕/model.onnx")).toBe(scratch);
    expect(fileAt(models, dir, "..\\Models\\孔\\.\\MODEL.onnx")).toBe(hole);
    expect(fileAt(models, dir, "d:/oi/models/孔/model.onnx")).toBe(hole);
    expect(fileAt(models, dir, "models/孔/model.onnx")).toBeUndefined();
    expect(fileAt(models, dir, "")).toBeUndefined();
    expect(fileAt(models, dir, 3)).toBeUndefined();
    for (const m of models) expect(fileAt(models, dir, relativePath(dir, m.path))).toBe(m);
});

test("哪个参数选模型、选什么任务的，建议阈值填到哪", () => {
    expect(modelTaskOf("detect.rf_detr", param("model_path"))).toBe("detect");
    expect(modelTaskOf("anomaly.dinomaly", param("model_path"))).toBe("anomaly");
    expect(modelTaskOf("detect.rf_detr", param("config_path"))).toBeNull();
    expect(modelTaskOf("locate.shape_match", param("model_path"))).toBeNull();
    expect(modelTaskOf("read.ocr", param("det_model_path"))).toBe("text_detect");
    expect(modelTaskOf("read.ocr_fixtured", param("rec_model_path"))).toBe("text_recognize");
    expect(modelTaskOf("read.ocr_font", param("font_path"))).toBeNull();
    expect(modelTaskOf("detect.rf_detr", param("det_model_path"))).toBeNull();
    const info = (...names: string[]) => ({ params: names.map(param) }) as OperatorInfo;
    expect(thresholdParam(info("model_path", "score_threshold"))?.name).toBe("score_threshold");
    expect(thresholdParam(info("threshold"))?.name).toBe("threshold");
    expect(thresholdParam(info("model_path"))).toBeNull();
});
