// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 图旁边列的输出（接口文档第 6 节）、格子的排法、数字的写法。

import { expect, test } from "@playwright/test";
import { gridSize, outputLimit } from "../../src/layout";
import type { OutputValue } from "../../src/live/messages";
import { limitText, oneLineText, outputItems, summarizeOutputs } from "../../src/outputs";
import { formatFixed, formatNumber } from "../../src/text";

function measurement(name: string, value: number | null, verdict = "pass") {
    return { name, value, unit: "mm", lower: 11.95, upper: 12.05, verdict };
}

test("测量值：一个数组里几个测量就是几项，NaN（null）的值写成“—”", () => {
    const outputs: Record<string, OutputValue> = {
        "gauge.measurements": {
            type: "std::vector<Measurement>",
            value: [measurement("width", 12.034), measurement("height", null, "unknown")],
        },
    };
    expect(outputItems(outputs)).toEqual([
        {
            kind: "measurement",
            key: "gauge.measurements",
            name: "width",
            value: 12.034,
            unit: "mm",
            lower: 11.95,
            upper: 12.05,
            verdict: "pass",
        },
        {
            kind: "measurement",
            key: "gauge.measurements",
            name: "height",
            value: null,
            unit: "mm",
            lower: 11.95,
            upper: 12.05,
            verdict: "unknown",
        },
    ]);
});

test("异常分数和简单类型列出来；几何类型、图像和形状不对的跳过", () => {
    const outputs: Record<string, OutputValue> = {
        "anomaly.result": { type: "AnomalyResult", value: { score: 0.731, heatmap: null } },
        "check.ok": { type: "bool", value: false },
        "count.n": { type: "std::int64_t", value: 1234567 },
        "fit.rms": { type: "double", value: null },
        "ocr.text": { type: "std::string", value: "LOT-42" },
        "locate.pose": { type: "Pose2D", value: { x_px: 1, y_px: 2 } },
        "detect.boxes": { type: "std::vector<Detection>", value: [] },
        "input.image": { type: "Image", value: { width: 2, height: 2 } },
        "bad.measurements": { type: "std::vector<Measurement>", value: "not an array" },
        "bad.bool": { type: "bool", value: "yes" },
    };
    expect(outputItems(outputs)).toEqual([
        { kind: "anomaly", key: "anomaly.result", score: 0.731 },
        { kind: "value", key: "check.ok", text: "否" },
        { kind: "value", key: "count.n", text: "1234567" },
        { kind: "value", key: "fit.rms", text: "—" },
        { kind: "text", key: "ocr.text", text: "LOT-42" },
    ]);
});

test("几台相机的工位：测量写明是哪台相机的，几台都有份的不写", () => {
    const type = "std::vector<Measurement>";
    const camera = (input?: string | null) =>
        outputItems({ "m.out": { type, value: [measurement("w", 1)], input } }).map((i) =>
            i.kind === "measurement" ? i.camera : "",
        );
    expect(camera("side")).toEqual(["side"]);
    expect(camera(null)).toEqual([undefined]);
    expect(camera()).toEqual([undefined]);
});

test("太多时只列前几项，超限的排到前面；放得下时照原来的顺序", () => {
    const value = [
        measurement("a", 12.0),
        measurement("b", 12.0),
        measurement("c", 13.0, "fail"),
        measurement("d", 12.0),
    ];
    const outputs: Record<string, OutputValue> = {
        "gauge.measurements": { type: "std::vector<Measurement>", value },
    };
    const names = (maxItems: number) =>
        summarizeOutputs(outputs, maxItems).items.map((i) =>
            i.kind === "measurement" ? i.name : "",
        );

    expect(names(4)).toEqual(["a", "b", "c", "d"]);
    expect(summarizeOutputs(outputs, 4).more).toBe(0);
    expect(names(2)).toEqual(["c", "a"]);
    expect(summarizeOutputs(outputs, 2).more).toBe(2);
    expect(summarizeOutputs({}, 3)).toEqual({ items: [], more: 0 });
});

test("读到的文字写成一行：几行用“；”隔开，没读到写“—”", () => {
    expect(oneLineText("LOT-42")).toBe("LOT-42");
    expect(oneLineText("LOT-42\r\n\n批号 7\n")).toBe("LOT-42；批号 7");
    expect(oneLineText("")).toBe("—");
    expect(oneLineText(" \n")).toBe("—");
});

test("上下限的写法", () => {
    expect(limitText(11.95, 12.05)).toBe("11.95 ~ 12.05");
    expect(limitText(0, null)).toBe("≥ 0");
    expect(limitText(null, 10)).toBe("≤ 10");
    expect(limitText(null, null)).toBe("");
});

test("数字：整数照原样，小数最多 6 位有效数字，没有值写“—”", () => {
    expect(formatNumber(36012)).toBe("36012");
    expect(formatNumber(9007199254740991)).toBe("9007199254740991");
    expect(formatNumber(-0)).toBe("0");
    expect(formatNumber(0.9100000262260437)).toBe("0.91");
    expect(formatNumber(1224.312)).toBe("1224.31");
    expect(formatNumber(-0.452)).toBe("-0.452");
    expect(formatNumber(null)).toBe("—");
    expect(formatNumber(Number.NaN)).toBe("—");
    expect(formatFixed(41.25)).toBe("41.3");
    expect(formatFixed(0.7310000061988831, 3)).toBe("0.731");
    expect(formatFixed(null)).toBe("—");
});

test("格子：列数取工位数的平方根向上取整（1、2、2×2、3×2、3×3、4×3）", () => {
    const sizes = [1, 2, 3, 4, 5, 6, 7, 9, 10, 12].map((n) => {
        const g = gridSize(n);
        return `${g.cols}×${g.rows}`;
    });
    expect(sizes).toEqual(["1×1", "2×1", "2×2", "2×2", "3×2", "3×2", "3×3", "3×3", "4×3", "4×3"]);
    expect(gridSize(0)).toEqual({ cols: 1, rows: 1 });
    expect([1, 2, 3].map((rows) => outputLimit({ cols: 3, rows }))).toEqual([6, 3, 2]);
});
