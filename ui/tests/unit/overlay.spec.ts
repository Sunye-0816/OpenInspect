// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 画在预览图上的形状：从流程输出（接口文档第 6 节）里取出来，坐标是原图像素。

import { expect, test } from "@playwright/test";
import type { OutputValue } from "../../src/live/messages";
import { drawShapes, MAX_SHAPES, overlayShapes, rectCorners } from "../../src/live/overlay";

function near(points: { x: number; y: number }[]): { x: number; y: number }[] {
    return points.map((p) => ({
        x: Math.round(p.x * 1000) / 1000,
        y: Math.round(p.y * 1000) / 1000,
    }));
}

test("旋转矩形的角：角度在图像上看逆时针为正（y 轴朝下）", () => {
    expect(near(rectCorners(10, 20, 4, 2, 0))).toEqual([
        { x: 8, y: 19 },
        { x: 12, y: 19 },
        { x: 12, y: 21 },
        { x: 8, y: 21 },
    ]);
    // 转 90°：宽的方向朝上（y 变小）。
    expect(near(rectCorners(10, 20, 4, 2, 90))).toEqual([
        { x: 9, y: 22 },
        { x: 9, y: 18 },
        { x: 11, y: 18 },
        { x: 11, y: 22 },
    ]);
});

test("每种几何输出取出要画的形状；单个和数组都认", () => {
    const outputs: Record<string, OutputValue> = {
        "locate.pose": {
            type: "Pose2D",
            value: { x_px: 100.5, y_px: 50.25, angle_deg: -0.452, scale: 1, score: 0.97 },
        },
        "locate.poses": { type: "std::vector<Pose2D>", value: [{ x_px: 1, y_px: 2 }] },
        "detect.boxes": {
            type: "std::vector<Detection>",
            value: [
                {
                    class_id: 2,
                    class_name: "scratch",
                    confidence: 0.9100000262260437,
                    box: { kind: "rect", cx: 300, cy: 220, width: 40, height: 18, angle_deg: 0 },
                    mask: null,
                },
                { class_id: 3, confidence: 0.5, box: { kind: "mask", mask: { width: 1 } } },
            ],
        },
        "roi.region": {
            type: "Region",
            value: {
                kind: "polygon",
                points: [
                    { x: 10, y: 20 },
                    { x: 110, y: 20 },
                    { x: 60, y: 95.5 },
                ],
            },
        },
        "fit.lines": {
            type: "std::vector<Line2D>",
            value: [{ p1_px: { x: 100, y: 200.5 }, p2_px: { x: 900, y: 210.25 }, rms: 0.01 }],
        },
        "fit.circles": {
            type: "std::vector<Circle2D>",
            value: [{ center_px: { x: 640.2, y: 480.7 }, radius_px: 120.33 }],
        },
    };
    expect(overlayShapes(outputs)).toEqual([
        { kind: "pose", at: { x: 100.5, y: 50.25 }, angleDeg: -0.452 },
        { kind: "pose", at: { x: 1, y: 2 }, angleDeg: 0 },
        {
            kind: "polygon",
            style: "detection",
            points: rectCorners(300, 220, 40, 18, 0),
            label: "scratch 0.91",
        },
        {
            kind: "polygon",
            style: "region",
            points: [
                { x: 10, y: 20 },
                { x: 110, y: 20 },
                { x: 60, y: 95.5 },
            ],
            label: null,
        },
        { kind: "line", from: { x: 100, y: 200.5 }, to: { x: 900, y: 210.25 } },
        { kind: "circle", center: { x: 640.2, y: 480.7 }, radius: 120.33 },
    ]);
});

test("掩膜、测量值、形状不对的不画；最多画 MAX_SHAPES 个", () => {
    const outputs: Record<string, OutputValue> = {
        "seg.region": { type: "Region", value: { kind: "mask", mask: { width: 2, height: 2 } } },
        "gauge.m": { type: "std::vector<Measurement>", value: [{ name: "w", value: 1 }] },
        "bad.pose": { type: "Pose2D", value: { x_px: null, y_px: 1 } },
        "bad.circle": {
            type: "std::vector<Circle2D>",
            value: [{ center_px: { x: 1, y: 1 }, radius_px: 0 }],
        },
        "bad.polygon": { type: "Region", value: { kind: "polygon", points: [{ x: 1 }] } },
    };
    expect(overlayShapes(outputs)).toEqual([]);

    const many = Array.from({ length: MAX_SHAPES + 10 }, (_, i) => ({ x_px: i, y_px: i }));
    const poses: Record<string, OutputValue> = {
        "locate.poses": { type: "std::vector<Pose2D>", value: many },
    };
    expect(overlayShapes(poses)).toHaveLength(MAX_SHAPES);
});

test("放大时首像素的中心、边界和亚像素坐标各自对齐，半径只缩放", () => {
    const points: number[][] = [];
    const noop = () => undefined;
    const ctx = {
        save: noop,
        restore: noop,
        beginPath: noop,
        stroke: noop,
        moveTo: (x: number, y: number) => points.push([x, y]),
        lineTo: (x: number, y: number) => points.push([x, y]),
        ellipse: (x: number, y: number, rx: number, ry: number) => points.push([x, y, rx, ry]),
    };
    drawShapes(
        ctx as unknown as CanvasRenderingContext2D,
        [
            { kind: "line", from: { x: -0.5, y: -0.5 }, to: { x: 0.25, y: 0.75 } },
            { kind: "circle", center: { x: 0, y: 0 }, radius: 2 },
        ],
        { x: 10, y: 20, scaleX: 32, scaleY: 16 },
        1,
    );
    expect(points).toEqual([
        [10, 20],
        [34, 40],
        [26, 28, 64, 32],
    ]);
});

test("读码、OCR 的标签只写读到的内容，写成一行，太长的截掉", () => {
    const label = (text: unknown) => {
        const shapes = overlayShapes({
            "read.codes": {
                type: "std::vector<Detection>",
                value: [
                    {
                        class_id: 0,
                        class_name: "DataMatrix",
                        confidence: 0.85,
                        text,
                        contours: [[0, 0, 10, 0, 10, 10, 0, 10]],
                    },
                ],
            },
        });
        const shape = shapes[0];
        return shape?.kind === "contours" ? shape.label : undefined;
    };
    expect(label("SN20261210-0815")).toBe("SN20261210-0815");
    expect(label("第一行\r\n二\u001d三 ")).toBe("第一行 二 三");
    expect(label("好".repeat(32))).toBe("好".repeat(32));
    expect(label("好".repeat(33))).toBe(`${"好".repeat(31)}…`);
    // 一个表情占两个 UTF-16 单元，不从中间截断。
    expect(label("😀".repeat(33))).toBe(`${"😀".repeat(31)}…`);
    expect(label("\n")).toBeNull();
    // 没有读到的内容：照别的检测写。
    expect(label("")).toBe("DataMatrix 0.85");
    expect(label(5)).toBe("DataMatrix 0.85");
});

test("类别和置信度的底色不出画布：贴着上边时写在角的下方，贴着右边时往左挪", () => {
    const labels: number[][] = [];
    const noop = () => undefined;
    const ctx = {
        canvas: { width: 200, height: 100 },
        save: noop,
        restore: noop,
        beginPath: noop,
        moveTo: noop,
        lineTo: noop,
        closePath: noop,
        stroke: noop,
        fillText: noop,
        measureText: () => ({ width: 60 }),
        fillRect: (x: number, y: number, w: number, h: number) => labels.push([x, y, w, h]),
    };
    const box = (cx: number, cy: number) => ({
        class_id: 0,
        class_name: "scratch",
        confidence: 0.9,
        box: { kind: "rect", cx, cy, width: 40, height: 20, angle_deg: 0 },
        mask: null,
    });
    const shapes = overlayShapes({
        "detect.boxes": {
            type: "std::vector<Detection>",
            // 放大平移后完全在窗口外面的框，不能留下贴边的标签。
            value: [
                box(30, 12),
                box(185, 60),
                box(100, 60),
                box(-30, 45),
                box(100, -15),
                box(225, 45),
                box(80, 120),
            ],
        },
    });
    drawShapes(
        ctx as unknown as CanvasRenderingContext2D,
        shapes,
        { x: 0, y: 0, scaleX: 1, scaleY: 1 },
        1,
    );
    // 底色宽 = 字宽 60 + 6，高 17；框的左上角从原图坐标换到画布坐标时各加半个像素。
    expect(labels).toEqual([
        [10.5, 2.5, 66, 17], // 上面放不下：写在角的下方
        [134, 33.5, 66, 17], // 右边放不下：往左挪到贴着右边
        [80.5, 33.5, 66, 17], // 都放得下：写在角的上方
    ]);
});

test("一件目标保留多个有效环，忽略坏环；旧记录、空轮廓或全部损坏时画框", () => {
    const outer = [0, 0, 40, 0, 40, 20, 0, 20];
    const hole = [10, 5, 20, 5, 20, 10];
    const bad = [
        null,
        {},
        [1, 2, 3, 4],
        [...outer, 1],
        [0, 0, 1, 1, null, 3],
        [0, 1, 2, 3, "4", 5],
        [1, 1, 2, 2, 3, NaN],
    ];
    const box = { kind: "rect", cx: 20, cy: 10, width: 40, height: 20 };
    const item = { box, class_id: 7, confidence: 0.875 };
    const shape = (v: unknown) =>
        overlayShapes({ result: { type: "std::vector<Detection>", value: [v] } });
    expect(shape({ ...item, contours: [...bad, hole, outer] })).toEqual([
        { kind: "contours", rings: [hole, outer], label: "7 0.88" },
    ]);
    for (const contours of [undefined, null, [], bad]) {
        expect(shape({ ...item, contours })).toEqual([
            {
                kind: "polygon",
                style: "detection",
                points: rectCorners(20, 10, 40, 20, 0),
                label: "7 0.88",
            },
        ]);
    }
});

test("多环合并奇偶填充，坐标先补半像素，标签只画在全局最高点旁", () => {
    const moves: number[][] = [],
        labels: number[][] = [],
        fills: string[] = [];
    const noop = () => undefined;
    const ctx = {
        canvas: { width: 500, height: 400 },
        save: noop,
        restore: noop,
        beginPath: noop,
        lineTo: noop,
        closePath: noop,
        stroke: noop,
        fillText: noop,
        moveTo: (x: number, y: number) => moves.push([x, y]),
        fill: (rule: string) => fills.push(rule),
        measureText: () => ({ width: 60 }),
        fillRect: (x: number, y: number) => labels.push([x, y]),
    };
    const shapes = overlayShapes({
        result: {
            type: "Detection",
            value: {
                class_name: "孔",
                contours: [
                    [2, 5, 3, 5, 3, 6],
                    [0, 4, 4.5, 1, 9, 9],
                ],
            },
        },
    });
    drawShapes(
        ctx as unknown as CanvasRenderingContext2D,
        shapes,
        { x: 10, y: 20, scaleX: 4, scaleY: 8 },
        1,
    );
    expect(moves).toEqual([
        [20, 64],
        [12, 56],
    ]);
    expect(fills).toEqual(["evenodd"]);
    expect(labels).toEqual([[30, 15]]);
    drawShapes(
        ctx as unknown as CanvasRenderingContext2D,
        shapes,
        { x: -200, y: 20, scaleX: 4, scaleY: 8 },
        1,
    );
    expect(labels).toHaveLength(1);
});

test("读文字分出来的一个个字只画框，整行的才写标签", () => {
    const box = { kind: "rotated_rect", cx: 5, cy: 5, width: 4, height: 6, angle_deg: 0 };
    const of = (class_name: string, text?: string) => ({
        type: "std::vector<Detection>",
        value: [{ class_id: 0, class_name, confidence: 1, box, text }],
    });
    const unlabelled = (output: ReturnType<typeof of>) =>
        overlayShapes({ output }).map((s) => s.kind === "polygon" && s.label === null);
    expect(unlabelled(of("text", "LOT"))).toEqual([false]);
    expect(unlabelled(of("char", "L"))).toEqual([true]);
    // 检测模型的类别刚好叫 char 的不受影响。
    expect(unlabelled(of("char"))).toEqual([false]);
});
