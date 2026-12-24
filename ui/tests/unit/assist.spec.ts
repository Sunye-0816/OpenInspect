// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 用标注助手时给它看哪一块、点过哪些点。

import { expect, test } from "@playwright/test";
import {
    askable,
    extendRegion,
    isMarked,
    type Prompt,
    type Rect,
    sameRegion,
    undoPrompt,
    visibleRegion,
} from "../../src/annotate/assist";

const image = { width: 1000, height: 800 };
const box = { width: 500, height: 400 };

test("看得见的那一块：裁到图里，差不多是整张图时不说", () => {
    expect(visibleRegion({ zoom: 0.5, cx: 500, cy: 400 }, box, image)).toBeNull();
    expect(visibleRegion({ zoom: 0.54, cx: 500, cy: 400 }, box, image)).toBeNull();
    expect(visibleRegion({ zoom: 2, cx: 500, cy: 400 }, box, image)).toEqual([375, 300, 250, 200]);
    // 靠着边：图外面的不算。
    expect(visibleRegion({ zoom: 2, cx: 0, cy: 800 }, box, image)).toEqual([0, 700, 125, 100]);
    // 没有整除的往外取整。
    expect(visibleRegion({ zoom: 3, cx: 500, cy: 400 }, box, image)).toEqual([416, 333, 168, 134]);
});

test("稍微挪一点、缩放一点，算好的那一块接着用", () => {
    const a: Rect = [100, 100, 400, 320];
    expect(sameRegion(a, a, image)).toBe(true);
    expect(sameRegion(a, [140, 90, 400, 320], image)).toBe(true);
    expect(sameRegion(a, [160, 100, 400, 320], image)).toBe(false);
    expect(sameRegion(a, [200, 180, 200, 160], image)).toBe(false);
    expect(sameRegion(null, null, image)).toBe(true);
    expect(sameRegion(null, a, image)).toBe(false);
    expect(sameRegion(null, [0, 0, 950, 750], image)).toBe(true);
});

test("补的点在外面时把那一块放大到包得住", () => {
    const region: Rect = [100, 100, 100, 100];
    const inside: Rect = [150, 150, 0, 0];
    const outside: Rect = [250, 120, 0, 0];
    const visible: Rect = [180, 50, 100, 100];
    expect(extendRegion(region, inside, visible)).toBe(region);
    expect(extendRegion(null, outside, visible)).toBeNull();
    expect(extendRegion(region, outside, visible)).toEqual([100, 50, 180, 150]);
    expect(extendRegion(region, outside, null)).toBeNull();
});

test("至少有一个目标上的点或者一个框才能问；一步一步退回", () => {
    const none: Prompt = { region: null, points: [[1, 1, 0]], box: null };
    expect(askable(null)).toBe(false);
    expect(askable(none)).toBe(false);
    expect(
        askable({
            ...none,
            points: [
                [1, 1, 0],
                [2, 2, 1],
            ],
        }),
    ).toBe(true);
    const boxed: Prompt = { ...none, box: [0, 0, 5, 5] };
    expect(askable(boxed)).toBe(true);
    const back = undoPrompt(boxed);
    expect(back).toEqual({ region: null, points: [], box: [0, 0, 5, 5] });
    expect(undoPrompt(back!)).toBeNull();
    expect(undoPrompt(none)).toBeNull();
});

test("找相同时标过的不再标一遍：外框大半重叠的算标过", () => {
    const marked = [{ class_id: 2, box: [100, 100, 40, 40] as Rect, polygons: [] }];
    expect(isMarked([104, 98, 40, 40], marked)).toBe(true);
    expect(isMarked([120, 100, 40, 40], marked)).toBe(false);
    expect(isMarked([140, 100, 40, 40], marked)).toBe(false);
    expect(isMarked([0, 0, 400, 400], marked)).toBe(false);
    expect(isMarked([100, 100, 40, 40], [])).toBe(false);
});
