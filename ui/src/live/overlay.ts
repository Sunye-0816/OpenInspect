// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 画在预览图上的流程输出（docs/api/service-api.md 第 6 节）：Pose2D 画十字和方向，Detection 画轮廓或框和类别、
// 置信度（读码、OCR 写读到的内容），Region 画矩形、旋转矩形、多边形，Line2D 画线段，Circle2D 画圆。坐标是原图的像素；掩膜和热力图
// 版本 1 只有尺寸、没有像素，不画。线宽、十字、字按屏幕像素固定，不随图缩放。
// 输出是服务发来的 JSON，形状不对的跳过，不报错。

import type { OutputValue } from "./messages";

export interface Point {
    x: number;
    y: number;
}

export type Shape =
    | { kind: "pose"; at: Point; angleDeg: number }
    | { kind: "polygon"; style: "detection" | "region"; points: Point[]; label: string | null }
    | { kind: "contours"; rings: number[][]; label: string | null }
    | { kind: "line"; from: Point; to: Point }
    | { kind: "circle"; center: Point; radius: number };

// 一张图上最多画这么多个，再多的不画（画多了看不清，也拖慢页面）。
export const MAX_SHAPES = 500;

const COLOR = {
    pose: "#22d3ee",
    detection: "#facc15",
    region: "#60a5fa",
    fit: "#f472b6",
} as const;

function isRecord(v: unknown): v is Record<string, unknown> {
    return typeof v === "object" && v !== null && !Array.isArray(v);
}

function finite(v: unknown): v is number {
    return typeof v === "number" && Number.isFinite(v);
}

function point(v: unknown): Point | null {
    return isRecord(v) && finite(v.x) && finite(v.y) ? { x: v.x, y: v.y } : null;
}

// 旋转矩形的四个角。角度在图像上看逆时针为正（y 轴朝下）：宽的方向是 (cos, -sin)，高的方向是 (sin, cos)。
export function rectCorners(
    cx: number,
    cy: number,
    width: number,
    height: number,
    angleDeg: number,
): Point[] {
    const t = (angleDeg * Math.PI) / 180;
    const ux = Math.cos(t) * (width / 2);
    const uy = -Math.sin(t) * (width / 2);
    const vx = Math.sin(t) * (height / 2);
    const vy = Math.cos(t) * (height / 2);
    return [
        { x: cx - ux - vx, y: cy - uy - vy },
        { x: cx + ux - vx, y: cy + uy - vy },
        { x: cx + ux + vx, y: cy + uy + vy },
        { x: cx - ux + vx, y: cy - uy + vy },
    ];
}

// Region 的轮廓；掩膜和看不懂的返回 null。
function regionPoints(v: unknown): Point[] | null {
    if (!isRecord(v)) return null;
    if (v.kind === "rect" || v.kind === "rotated_rect") {
        if (!finite(v.cx) || !finite(v.cy) || !finite(v.width) || !finite(v.height)) return null;
        const angle = v.kind === "rotated_rect" && finite(v.angle_deg) ? v.angle_deg : 0;
        return rectCorners(v.cx, v.cy, v.width, v.height, angle);
    }
    if (v.kind === "polygon" && Array.isArray(v.points)) {
        const points = v.points.map(point);
        if (points.length < 2 || points.some((p) => p === null)) return null;
        return points as Point[];
    }
    return null;
}

// 标签上最多写这么多个字，再长的截掉：二维码里可能有几百个字，全写上去把图盖住了。
const MAX_LABEL_CHARS = 32;

// 读到的文字写成一行：换行和看不见的控制字符换成空格。
function textLabel(text: string): string {
    const chars = [...text.replace(/[\u0000-\u001f\u007f-\u009f]+/g, " ").trim()];
    if (chars.length <= MAX_LABEL_CHARS) return chars.join("");
    return `${chars.slice(0, MAX_LABEL_CHARS - 1).join("")}…`;
}

function detectionLabel(d: Record<string, unknown>): string | null {
    // 读文字分出来的一个个字只画框：挨得太近，标签会互相盖住，整行的标签已经写了内容。
    if (d.class_name === "char" && typeof d.text === "string" && d.text !== "") return null;
    // 读码、OCR 只写读到的内容，码制和置信度要看时在试跑结果、记录的原始数据里。
    if (typeof d.text === "string" && d.text !== "") return textLabel(d.text) || null;
    const name =
        typeof d.class_name === "string" && d.class_name !== ""
            ? d.class_name
            : finite(d.class_id)
              ? String(d.class_id)
              : "";
    const confidence = finite(d.confidence) ? d.confidence.toFixed(2) : "";
    const label = `${name} ${confidence}`.trim();
    return label === "" ? null : label;
}

// 保留平铺坐标，绘制时直接读，避免为大轮廓的每个点建对象。
function validRing(v: unknown): v is number[] {
    return Array.isArray(v) && v.length >= 6 && v.length % 2 === 0 && v.every(finite);
}

function shapeOf(type: string, v: unknown): Shape | null {
    if (!isRecord(v)) return null;
    switch (type) {
        case "Pose2D":
            return finite(v.x_px) && finite(v.y_px)
                ? {
                      kind: "pose",
                      at: { x: v.x_px, y: v.y_px },
                      angleDeg: finite(v.angle_deg) ? v.angle_deg : 0,
                  }
                : null;
        case "Detection": {
            if (Array.isArray(v.contours)) {
                const rings = v.contours.filter(validRing);
                if (rings.length > 0) return { kind: "contours", rings, label: detectionLabel(v) };
            }
            const points = regionPoints(v.box);
            if (points === null) return null;
            return { kind: "polygon", style: "detection", points, label: detectionLabel(v) };
        }
        case "Region": {
            const points = regionPoints(v);
            return points === null
                ? null
                : { kind: "polygon", style: "region", points, label: null };
        }
        case "Line2D": {
            const from = point(v.p1_px);
            const to = point(v.p2_px);
            return from === null || to === null ? null : { kind: "line", from, to };
        }
        case "Circle2D": {
            const center = point(v.center_px);
            if (center === null || !finite(v.radius_px) || v.radius_px <= 0) return null;
            return { kind: "circle", center, radius: v.radius_px };
        }
        default:
            return null;
    }
}

// 端口类型写作 T 或 std::vector<T>（同 PortDef::type），这里只认要画的几种。
function elementType(portType: string): string {
    const m = /^std::vector<(.+)>$/.exec(portType);
    return m === null ? portType : (m[1] ?? "");
}

export function overlayShapes(
    outputs: Readonly<Record<string, OutputValue>>,
    limit = MAX_SHAPES,
): Shape[] {
    const shapes: Shape[] = [];
    for (const out of Object.values(outputs)) {
        if (!isRecord(out) || typeof out.type !== "string") continue;
        const type = elementType(out.type);
        const values = Array.isArray(out.value) ? out.value : [out.value];
        for (const v of values) {
            if (shapes.length >= limit) return shapes;
            const shape = shapeOf(type, v);
            if (shape !== null) shapes.push(shape);
        }
    }
    return shapes;
}

// (x, y) 是画布上图像的左上边界。scaleX、scaleY 是一个原图像素占多少个画布像素。
export interface Placement {
    x: number;
    y: number;
    scaleX: number;
    scaleY: number;
}

// 先用深色描一遍宽一点的边，再用颜色描，亮的图和暗的图上都看得清。
function strokeTwice(ctx: CanvasRenderingContext2D, color: string, width: number): void {
    ctx.strokeStyle = "rgb(0 0 0 / 70%)";
    ctx.lineWidth = width + 2;
    ctx.stroke();
    ctx.strokeStyle = color;
    ctx.lineWidth = width;
    ctx.stroke();
}

// ratio 是画布像素和屏幕像素（CSS 像素）之比，线宽、十字、字的大小按屏幕像素算。
export function drawShapes(
    ctx: CanvasRenderingContext2D,
    shapes: readonly Shape[],
    place: Placement,
    ratio: number,
): void {
    if (shapes.length === 0) return;
    // oi/types.h 以左上角像素的中心为 (0, 0)。画布从图像边界开始，缩放前先补半个原图像素。
    const px = (p: Point) => ({
        x: place.x + (p.x + 0.5) * place.scaleX,
        y: place.y + (p.y + 0.5) * place.scaleY,
    });
    // 最高点上方放不下时改放下方，靠近右边时往左挪。
    const drawLabel = (label: string, topX: number, topY: number) => {
        const color = COLOR.detection;
        const w = ctx.measureText(label).width + 6 * ratio;
        const h = 17 * ratio;
        const x = Math.max(0, Math.min(topX, ctx.canvas.width - w));
        const y = topY - h >= 0 ? topY - h : Math.max(0, topY);
        ctx.fillStyle = color;
        ctx.fillRect(x, y, w, h);
        ctx.fillStyle = "#111827";
        ctx.fillText(label, x + 3 * ratio, y + h - 2 * ratio);
    };
    const width = 2 * ratio;
    ctx.save();
    ctx.lineJoin = "round";
    ctx.lineCap = "round";
    ctx.font = `bold ${13 * ratio}px sans-serif`;
    ctx.textBaseline = "bottom";
    for (const shape of shapes) {
        ctx.beginPath();
        switch (shape.kind) {
            case "pose": {
                const c = px(shape.at);
                const t = (shape.angleDeg * Math.PI) / 180;
                const ux = Math.cos(t);
                const uy = -Math.sin(t);
                const arm = 10 * ratio;
                // 十字跟着角度转，朝向那一边画长一点，看得出方向。
                ctx.moveTo(c.x - ux * arm, c.y - uy * arm);
                ctx.lineTo(c.x + ux * arm * 2.4, c.y + uy * arm * 2.4);
                ctx.moveTo(c.x + uy * arm, c.y - ux * arm);
                ctx.lineTo(c.x - uy * arm, c.y + ux * arm);
                strokeTwice(ctx, COLOR.pose, width);
                break;
            }
            case "contours": {
                // 一个目标的所有环共用一个路径，孔的方向和先后都不影响填色。
                let topX = 0,
                    topY = Infinity,
                    bottom = -Infinity,
                    left = Infinity,
                    right = -Infinity;
                for (const ring of shape.rings) {
                    for (let i = 0; i < ring.length; i += 2) {
                        const x = place.x + (ring[i]! + 0.5) * place.scaleX;
                        const y = place.y + (ring[i + 1]! + 0.5) * place.scaleY;
                        if (i === 0) ctx.moveTo(x, y);
                        else ctx.lineTo(x, y);
                        if (y < topY) {
                            topX = x;
                            topY = y;
                        }
                        bottom = Math.max(bottom, y);
                        left = Math.min(left, x);
                        right = Math.max(right, x);
                    }
                    ctx.closePath();
                }
                if (bottom < 0 || topY > ctx.canvas.height || right < 0 || left > ctx.canvas.width)
                    break;
                ctx.fillStyle = COLOR.detection + "33";
                ctx.fill("evenodd");
                strokeTwice(ctx, COLOR.detection, width);
                if (shape.label !== null) drawLabel(shape.label, topX, topY);
                break;
            }
            case "polygon": {
                const points = shape.points.map(px);
                // 放大平移后整框在画布外，标签也要跟着离开，不能被挤到画布边缘。
                if (
                    shape.label !== null &&
                    (points.every((p) => p.x < 0) ||
                        points.every((p) => p.x > ctx.canvas.width) ||
                        points.every((p) => p.y < 0) ||
                        points.every((p) => p.y > ctx.canvas.height))
                )
                    break;
                points.forEach((p, i) => (i === 0 ? ctx.moveTo(p.x, p.y) : ctx.lineTo(p.x, p.y)));
                ctx.closePath();
                const color = COLOR[shape.style];
                strokeTwice(ctx, color, width);
                if (shape.label !== null) {
                    const top = points.reduce((a, b) => (b.y < a.y ? b : a));
                    drawLabel(shape.label, top.x, top.y);
                }
                break;
            }
            case "line": {
                const a = px(shape.from);
                const b = px(shape.to);
                ctx.moveTo(a.x, a.y);
                ctx.lineTo(b.x, b.y);
                strokeTwice(ctx, COLOR.fit, width);
                break;
            }
            case "circle": {
                const c = px(shape.center);
                const rx = shape.radius * place.scaleX;
                const ry = shape.radius * place.scaleY;
                ctx.ellipse(c.x, c.y, rx, ry, 0, 0, 2 * Math.PI);
                strokeTwice(ctx, COLOR.fit, width);
                break;
            }
        }
    }
    ctx.restore();
}
