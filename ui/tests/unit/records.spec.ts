// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0

import { expect, test } from "@playwright/test";
import { recordQuery, appendUnique } from "../../src/records";

test("按本地日历取左闭右开范围，保留重复的工位和判定参数", () => {
    const now = new Date(2026, 0, 3, 17);
    for (const [when, begin, end] of [
        ["今天", 3, 4],
        ["昨天", 2, 3],
        ["最近 7 天", -3, 4],
    ] as const) {
        const p = recordQuery(when, [], [], "", "", "", now);
        expect(Date.parse(p.get("from")!)).toBe(+new Date(2026, 0, begin));
        expect(Date.parse(p.get("to")!)).toBe(+new Date(2026, 0, end));
    }
    expect(recordQuery("全部", [], [], "", "").has("from")).toBe(false);
    const p = recordQuery(
        "自定义",
        ["a", "b"],
        ["error", "fail"],
        "2026-01-01T04:30",
        "2026-01-02T00:00",
        "SN 中文&1",
    );
    expect(new URLSearchParams(p.toString()).get("part_id")).toBe("SN 中文&1");
    expect(p.getAll("station")).toEqual(["a", "b"]);
    expect(p.getAll("outcome")).toEqual(["error", "fail"]);
    expect(p.get("from")).toMatch(/T04:30:00[+-]\d\d:\d\d$/);
    expect(Date.parse(p.get("from")!)).toBe(+new Date(2026, 0, 1, 4, 30));
    expect(Date.parse(p.get("to")!)).toBe(+new Date(2026, 0, 2));
});

test("翻页按编号去重", () => {
    expect(appendUnique([{ id: 3 }, { id: 2 }], [{ id: 2 }, { id: 1 }, { id: 1 }])).toEqual([
        { id: 3 },
        { id: 2 },
        { id: 1 },
    ]);
});
