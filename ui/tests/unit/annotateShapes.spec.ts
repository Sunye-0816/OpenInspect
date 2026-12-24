// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 标注页改形状的纯函数：画、拖、点中哪个；看图的位置。

import { expect, test } from "@playwright/test";
import {
    dragHandle,
    handlesOf,
    makeBox,
    makePolygon,
    moveObject,
    pickHandle,
    pickObject,
    removeVertex,
} from "../../src/annotate/shapes";
import { fitView, panBy, toImage, toScreen, zoomAt } from "../../src/annotate/view";
import type { LabelObject } from "../../src/api/types";

const size = { width: 200, height: 100 };
const box = (class_id: number, ...b: [number, number, number, number]): LabelObject => ({
    class_id,
    box: b,
    polygons: [],
});
const triangle = makePolygon(1, [10, 10, 50, 10, 10, 50], size)!;

test("画框：哪个角先画都行，超出图的裁掉，没有面积的不要", () => {
    expect(makeBox(2, [50, 60], [10.126, 20], size)).toEqual(box(2, 10.13, 20, 39.87, 40));
    expect(makeBox(1, [-5, -5], [300, 40], size)).toEqual(box(1, 0, 0, 200, 40));
    expect(makeBox(1, [10, 10], [10, 40], size)).toBeNull();
    expect(makeBox(1, [250, 10], [300, 40], size)).toBeNull();
});

test("画轮廓：双击收尾多出来的点去掉，点不够、没有面积的不要", () => {
    expect(triangle).toEqual({
        class_id: 1,
        box: [10, 10, 40, 40],
        polygons: [[10, 10, 50, 10, 10, 50]],
    });
    const doubled = makePolygon(1, [10, 10, 50, 10, 10, 50, 10, 50, 10, 10], size);
    expect(doubled).toEqual(triangle);
    expect(makePolygon(1, [10, 10, 50, 10], size)).toBeNull();
    expect(makePolygon(1, [10, 10, 20, 10, 30, 10], size)).toBeNull();
});

test("挪动：碰到图的边就停，形状不变", () => {
    expect(moveObject(box(1, 10, 10, 20, 20), 500, -500, size)).toEqual(box(1, 180, 0, 20, 20));
    const moved = moveObject(triangle, 5, 200, size);
    expect(moved.polygons).toEqual([[15, 60, 55, 60, 15, 100]]);
    expect(moved.box).toEqual([15, 60, 40, 40]);
});

test("拖框的角和边：能拖过对边；拖成一条线时不变", () => {
    const o = box(1, 10, 10, 20, 20);
    const at = (x: number, y: number) => pickHandle(handlesOf(o), x, y, 1)!;
    expect(handlesOf(o)).toHaveLength(8);
    expect(dragHandle(o, at(30, 30), 40, 50, size)).toEqual(box(1, 10, 10, 30, 40));
    expect(dragHandle(o, at(20, 10), 90, 5, size)).toEqual(box(1, 10, 5, 20, 25));
    expect(dragHandle(o, at(10, 20), 50, 0, size)).toEqual(box(1, 30, 10, 20, 20));
    expect(dragHandle(o, at(10, 20), 30, 0, size)).toBe(o);
});

test("拖轮廓的点、在两个点中间加一个点、去掉一个点", () => {
    const handles = handlesOf(triangle);
    expect(handles).toHaveLength(6);
    const vertex = pickHandle(handles, 49, 11, 5)!;
    expect(vertex.kind).toBe("vertex");
    expect(dragHandle(triangle, vertex, 60, 0, size).polygons).toEqual([[10, 10, 60, 0, 10, 50]]);
    const middle = pickHandle(handles, 10, 30, 5)!; // 最后一个点和第一个点中间
    const four = dragHandle(triangle, middle, 0, 30, size);
    expect(four.polygons).toEqual([[10, 10, 50, 10, 10, 50, 0, 30]]);
    expect(four.box).toEqual([0, 10, 50, 40]);
    expect(removeVertex(four, 0, 3)).toEqual(triangle);
    expect(removeVertex(triangle, 0, 0)).toBe(triangle); // 至少 3 个点
    expect(pickHandle(handles, 100, 90, 5)).toBeNull();
});

test("点中哪个：叠着时取小的，轮廓按形状算，很小的目标放宽一点", () => {
    const objects = [box(1, 0, 0, 100, 100), triangle, box(1, 150, 50, 2, 2)];
    expect(pickObject(objects, 15, 15)).toBe(1);
    expect(pickObject(objects, 45, 45)).toBe(0); // 在三角形的外框里，不在三角形里
    expect(pickObject(objects, 120, 50)).toBe(-1);
    expect(pickObject(objects, 154, 54)).toBe(-1);
    expect(pickObject(objects, 154, 54, 3)).toBe(2);
});

test("看图的位置：适应窗口、按光标缩放、挪动不出图", () => {
    const window = { width: 400, height: 400 };
    const fit = fitView(size, window);
    expect(fit).toEqual({ zoom: 1.92, cx: 100, cy: 50 });
    const at = toImage(fit, window, 300, 220);
    const closer = zoomAt(fit, size, window, 2, 300, 220);
    expect(closer.zoom).toBeCloseTo(3.84);
    const [x, y] = toImage(closer, window, 300, 220);
    expect(x).toBeCloseTo(at[0]);
    expect(y).toBeCloseTo(at[1]);
    expect(toScreen(closer, window, x, y)[0]).toBeCloseTo(300);
    expect(zoomAt(fit, size, window, 1000, 0, 0).zoom).toBe(40);
    expect(zoomAt(fit, size, window, 0.001, 0, 0).zoom).toBeCloseTo(0.96);
    expect(panBy(fit, size, window, 9999, -9999)).toEqual({ zoom: 1.92, cx: 0, cy: 100 });
});
