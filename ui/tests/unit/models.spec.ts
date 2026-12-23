// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0

import { expect, test } from "@playwright/test";
import { classResults, sizeText } from "../../src/models";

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
