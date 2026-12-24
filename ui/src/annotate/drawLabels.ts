// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 把图和标注画到标注页的画布上。线宽、点的大小都按屏幕像素，放大缩小都一样粗。

import type { LabelObject } from "../api/types";
import type { Prompt, Rect } from "./assist";
import type { Handle, Size } from "./shapes";
import { toImage, type View } from "./view";

// 类别的颜色：按编号轮着用，改名、换顺序都不变。
const COLORS = [
    "#ff5a5f",
    "#2fd07f",
    "#4c9aff",
    "#ffc53d",
    "#c77dff",
    "#22d3ee",
    "#ff922b",
    "#f783ac",
    "#a9e34b",
    "#8c9eff",
];

export function classColor(id: number): string {
    return COLORS[(id - 1) % COLORS.length] ?? COLORS[0]!;
}

export interface Scene {
    bitmap: ImageBitmap | null;
    objects: readonly LabelObject[];
    names: ReadonlyMap<number, string>;
    // 目标都是自动标的、还没确认时，每个有多大把握。
    suggested: readonly number[] | undefined;
    selected: number | null;
    handles: readonly Handle[];
    // 正在画的：多边形点过的点（加上光标），或者拖出来的框。
    draft: { classId: number; points: readonly number[]; closed: boolean } | null;
    // 助手给的，还没收下；dropped 是其中去掉的。prompt 是给它看的：点过的点、拖的框。
    proposals: readonly LabelObject[];
    dropped: readonly LabelObject[];
    prompt: { points: Prompt["points"]; boxes: readonly Rect[] };
}

function tracePath(ctx: CanvasRenderingContext2D, flat: readonly number[], closed = true): void {
    for (let i = 0; i + 1 < flat.length; i += 2) {
        if (i === 0) ctx.moveTo(flat[0]!, flat[1]!);
        else ctx.lineTo(flat[i]!, flat[i + 1]!);
    }
    if (closed) ctx.closePath();
}

function drawObject(ctx: CanvasRenderingContext2D, o: LabelObject, px: number, selected: boolean) {
    const color = classColor(o.class_id);
    ctx.beginPath();
    if (o.polygons.length === 0) ctx.rect(...o.box);
    for (const flat of o.polygons) tracePath(ctx, flat);
    ctx.globalAlpha = selected ? 0.35 : 0.18;
    ctx.fillStyle = color;
    ctx.fill();
    ctx.globalAlpha = 1;
    ctx.lineWidth = (selected ? 3 : 2) * px;
    ctx.strokeStyle = color;
    ctx.stroke();
}

// 助手给的：虚线，和标好的分得开。去掉的只留淡淡的边，再点一下还能要回来。
function drawProposal(ctx: CanvasRenderingContext2D, o: LabelObject, px: number, kept: boolean) {
    ctx.beginPath();
    if (o.polygons.length === 0) ctx.rect(...o.box);
    for (const flat of o.polygons) tracePath(ctx, flat);
    ctx.globalAlpha = kept ? 0.3 : 0;
    ctx.fillStyle = classColor(o.class_id);
    ctx.fill();
    ctx.globalAlpha = kept ? 1 : 0.35;
    ctx.lineWidth = 2 * px;
    ctx.strokeStyle = "#111827";
    ctx.stroke();
    ctx.setLineDash([6 * px, 4 * px]);
    ctx.strokeStyle = "#ffffff";
    ctx.stroke();
    ctx.setLineDash([]);
    ctx.globalAlpha = 1;
}

// 点过的点：加号是目标，减号是不要的地方。
function drawPrompt(ctx: CanvasRenderingContext2D, { points, boxes }: Scene["prompt"], px: number) {
    ctx.lineWidth = 1.5 * px;
    ctx.strokeStyle = "#ffffff";
    ctx.setLineDash([3 * px, 3 * px]);
    for (const box of boxes) ctx.strokeRect(...box);
    ctx.setLineDash([]);
    for (const [x, y, wanted] of points) {
        ctx.beginPath();
        ctx.arc(x, y, 7 * px, 0, 2 * Math.PI);
        ctx.fillStyle = wanted === 1 ? "#15803d" : "#b91c1c";
        ctx.fill();
        ctx.strokeStyle = "#ffffff";
        ctx.moveTo(x - 4 * px, y);
        ctx.lineTo(x + 4 * px, y);
        if (wanted === 1) {
            ctx.moveTo(x, y - 4 * px);
            ctx.lineTo(x, y + 4 * px);
        }
        ctx.stroke();
    }
}

// ratio 是一个 CSS 像素有几个画布像素。
export function drawScene(
    canvas: HTMLCanvasElement,
    scene: Scene,
    view: View,
    box: Size,
    ratio: number,
): void {
    const ctx = canvas.getContext("2d");
    if (ctx === null) return;
    ctx.setTransform(1, 0, 0, 1, 0, 0);
    ctx.clearRect(0, 0, canvas.width, canvas.height);
    if (scene.bitmap === null) return;
    // 之后都按原图坐标画。
    const [left, top] = toImage(view, box, 0, 0);
    const k = view.zoom * ratio;
    ctx.setTransform(k, 0, 0, k, -left * k, -top * k);
    ctx.imageSmoothingEnabled = view.zoom < 2; // 放得很大时看得清每个像素
    ctx.imageSmoothingQuality = "medium";
    ctx.drawImage(scene.bitmap, 0, 0);

    const px = 1 / view.zoom; // 一个屏幕像素是几个原图像素
    ctx.lineJoin = "round";
    scene.objects.forEach((o, i) => {
        if (i === scene.selected) return;
        if (scene.suggested !== undefined) drawProposal(ctx, o, px, true);
        else drawObject(ctx, o, px, false);
    });
    const selected = scene.selected === null ? undefined : scene.objects[scene.selected];
    if (selected !== undefined) drawObject(ctx, selected, px, true);
    for (const o of scene.dropped) drawProposal(ctx, o, px, false);
    for (const o of scene.proposals) drawProposal(ctx, o, px, true);

    // 类别名写在外框的左上角。
    ctx.font = `${12 * px}px "Microsoft YaHei", "PingFang SC", "Noto Sans CJK SC", sans-serif`;
    ctx.textBaseline = "bottom";
    for (const [i, o] of scene.objects.entries()) {
        const score = scene.suggested?.[i];
        const sure = score === undefined ? "" : ` ${Math.round(score * 100)}%`;
        const name = (scene.names.get(o.class_id) ?? "") + sure;
        const y = Math.max(o.box[1], 16 * px);
        ctx.fillStyle = classColor(o.class_id);
        ctx.fillRect(o.box[0], y - 16 * px, ctx.measureText(name).width + 8 * px, 16 * px);
        ctx.fillStyle = "#111827";
        ctx.fillText(name, o.box[0] + 4 * px, y - 1 * px);
    }

    for (const h of scene.handles) {
        const r = (h.kind === "middle" ? 3 : 4.5) * px;
        ctx.beginPath();
        if (h.kind === "box") ctx.rect(h.x - r, h.y - r, 2 * r, 2 * r);
        else ctx.arc(h.x, h.y, r, 0, 2 * Math.PI);
        ctx.globalAlpha = h.kind === "middle" ? 0.6 : 1;
        ctx.fillStyle = "#ffffff";
        ctx.fill();
        ctx.lineWidth = 1.5 * px;
        ctx.strokeStyle = "#111827";
        ctx.stroke();
    }
    ctx.globalAlpha = 1;

    drawPrompt(ctx, scene.prompt, px);
    if (scene.draft !== null) {
        const { points, closed, classId } = scene.draft;
        ctx.beginPath();
        tracePath(ctx, points, closed);
        ctx.lineWidth = 2 * px;
        ctx.strokeStyle = classColor(classId);
        ctx.stroke();
        ctx.fillStyle = "#ffffff";
        for (let i = 0; !closed && i + 3 < points.length; i += 2) {
            ctx.beginPath();
            ctx.arc(points[i]!, points[i + 1]!, (i === 0 ? 5 : 3) * px, 0, 2 * Math.PI);
            ctx.fill();
        }
    }
}
