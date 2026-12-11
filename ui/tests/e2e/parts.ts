// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 截图和性能测试用的合成零件图和对应的流程输出：深色台面上一块亮的板子，左右两个圆孔；NG 的件多一道划痕，
// 彩色相机看的件中间贴一张标签。几何都按原图坐标给（同流程输出），画预览图时按服务的规则缩小
// （docs/api/service-api.md 第 5 节：取整数 k，宽高除以 k 向上取整）。

import type { OutputValue } from "../../src/live/messages";

export interface Part {
    source_width: number; // 相机原图的尺寸
    source_height: number;
    channels: 1 | 3;
    cx: number; // 板子中心，原图像素
    cy: number;
    width: number; // 板长、板宽，原图像素
    height: number;
    angle_deg: number; // 图像上看逆时针为正
    scratch?: boolean;
    label?: boolean;
}

export interface PreviewImage {
    width: number;
    height: number;
    channels: 1 | 3;
    source_width: number;
    source_height: number;
    pixels: Uint8Array; // 紧排，彩色为 BGR
}

// 服务按 max_side 缩小以后的预览图尺寸。
export function previewSize(
    sourceWidth: number,
    sourceHeight: number,
    maxSide: number,
): { width: number; height: number } {
    const k = Math.max(1, Math.ceil(Math.max(sourceWidth, sourceHeight) / maxSide));
    return { width: Math.ceil(sourceWidth / k), height: Math.ceil(sourceHeight / k) };
}

// 板子上的位置都按板长（u 方向）、板宽（v 方向）的比例给。
const HOLE_U = 0.33; // 孔心离板子中心多远
const HOLE_R = 0.11; // 孔的半径（占板宽）
const CORNER_R = 0.08; // 圆角半径（占板宽）
const SCRATCH = { u1: -0.13, v1: -0.3, u2: 0.09, v2: -0.12 }; // 划痕的两端
const SCRATCH_WIDTH = 12; // 划痕宽，原图像素
const LABEL = { u: 0.16, v: 0.32 }; // 标签的半长、半宽

// 板子坐标 (u, v) 到原图坐标：u 沿 (cos, −sin)，v 沿 (sin, cos)（同 Pose2D 的角度）。
function toImage(part: Part, u: number, v: number): { x: number; y: number } {
    const t = (part.angle_deg * Math.PI) / 180;
    return {
        x: part.cx + u * Math.cos(t) + v * Math.sin(t),
        y: part.cy - u * Math.sin(t) + v * Math.cos(t),
    };
}

function holes(part: Part): { u: number; v: number; r: number }[] {
    return [-1, 1].map((s) => ({ u: s * HOLE_U * part.width, v: 0, r: HOLE_R * part.height }));
}

// 线段 (x1, y1)-(x2, y2) 到点的距离的平方。
function segmentDistance2(
    x: number,
    y: number,
    x1: number,
    y1: number,
    x2: number,
    y2: number,
): number {
    const dx = x2 - x1;
    const dy = y2 - y1;
    const t = Math.max(0, Math.min(1, ((x - x1) * dx + (y - y1) * dy) / (dx * dx + dy * dy)));
    const ex = x1 + t * dx - x;
    const ey = y1 + t * dy - y;
    return ex * ex + ey * ey;
}

// 原图坐标 (x, y) 处的颜色（B、G、R，灰度图三个一样）。
function shader(part: Part): (x: number, y: number, out: number[]) => void {
    const t = (part.angle_deg * Math.PI) / 180;
    const cos = Math.cos(t);
    const sin = Math.sin(t);
    const hw = part.width / 2;
    const hh = part.height / 2;
    const corner = CORNER_R * part.height;
    const hole = holes(part);
    const s = {
        u1: SCRATCH.u1 * part.width,
        v1: SCRATCH.v1 * part.height,
        u2: SCRATCH.u2 * part.width,
        v2: SCRATCH.v2 * part.height,
    };
    const scratch2 = (SCRATCH_WIDTH / 2) ** 2;
    const lu = LABEL.u * part.width;
    const lv = LABEL.v * part.height;
    return (x, y, out) => {
        const dx = x - part.cx;
        const dy = y - part.cy;
        const u = dx * cos - dy * sin;
        const v = dx * sin + dy * cos;
        const qx = Math.max(Math.abs(u) - (hw - corner), 0);
        const qy = Math.max(Math.abs(v) - (hh - corner), 0);
        if (Math.abs(u) > hw || Math.abs(v) > hh || qx * qx + qy * qy > corner * corner) {
            // 台面：中间亮一点，四角暗。
            const nx = x / part.source_width - 0.5;
            const ny = y / part.source_height - 0.5;
            out[0] = out[1] = out[2] = 66 - 60 * (nx * nx + ny * ny);
            return;
        }
        for (const h of hole) {
            if ((u - h.u) ** 2 + (v - h.v) ** 2 <= h.r * h.r) {
                out[0] = out[1] = out[2] = 26;
                return;
            }
        }
        if (part.label === true && Math.abs(u) <= lu && Math.abs(v) <= lv) {
            const a = u / lu;
            const b = v / lv;
            if (b < -0.55) {
                out[0] = 44;
                out[1] = 40;
                out[2] = 200; // 红色的条
            } else if (b > -0.35 && b < 0.75 && Math.abs(a) < 0.85) {
                const k = Math.floor((a + 0.85) / 0.034);
                const black = (k * 7919) % 5 < 2; // 条码：宽窄不一的黑条
                out[0] = out[1] = out[2] = black ? 22 : 236;
            } else {
                out[0] = out[1] = out[2] = 236;
            }
            return;
        }
        let g = 176 + 26 * (u / part.width) - 12 * (v / part.height);
        if (part.scratch === true && segmentDistance2(u, v, s.u1, s.v1, s.u2, s.v2) <= scratch2) {
            g -= 90;
        }
        // 彩色相机里金属偏暖一点。
        out[0] = part.channels === 3 ? g - 10 : g;
        out[1] = part.channels === 3 ? g - 3 : g;
        out[2] = part.channels === 3 ? g + 5 : g;
    };
}

const SUBSAMPLES = [0.25, 0.75] as const;

// 按预览图尺寸画：每个像素取 2×2 个点平均（边缘不起锯齿），再加一点噪声（像相机）。
export function renderPart(part: Part, width: number, height: number, seed = 1): PreviewImage {
    const shade = shader(part);
    const channels = part.channels;
    const pixels = new Uint8Array(width * height * channels);
    const kx = part.source_width / width;
    const ky = part.source_height / height;
    const sample = [0, 0, 0];
    let state = seed >>> 0;
    for (let py = 0; py < height; py++) {
        for (let px = 0; px < width; px++) {
            let b = 0;
            let g = 0;
            let r = 0;
            for (const oy of SUBSAMPLES) {
                for (const ox of SUBSAMPLES) {
                    shade((px + ox) * kx, (py + oy) * ky, sample);
                    b += sample[0] ?? 0;
                    g += sample[1] ?? 0;
                    r += sample[2] ?? 0;
                }
            }
            state = (Math.imul(state, 1664525) + 1013904223) >>> 0;
            const noise = (state / 2 ** 32 - 0.5) * 10;
            const i = (py * width + px) * channels;
            if (channels === 1) {
                pixels[i] = Math.round(b / 4 + noise);
            } else {
                pixels[i] = Math.round(b / 4 + noise);
                pixels[i + 1] = Math.round(g / 4 + noise);
                pixels[i + 2] = Math.round(r / 4 + noise);
            }
        }
    }
    return {
        width,
        height,
        channels,
        source_width: part.source_width,
        source_height: part.source_height,
        pixels,
    };
}

// 下面是这块板子对应的流程输出（docs/api/service-api.md 第 6 节的写法）。

export function pose(part: Part, score = 0.97): OutputValue {
    return {
        type: "Pose2D",
        value: { x_px: part.cx, y_px: part.cy, angle_deg: part.angle_deg, scale: 1, score },
    };
}

export function holeCircles(part: Part): OutputValue {
    return {
        type: "std::vector<Circle2D>",
        value: holes(part).map((h) => ({
            center_px: toImage(part, h.u, h.v),
            radius_px: h.r,
            rms: 0.21,
            score: 0.99,
        })),
    };
}

// 板子上下两条长边（去掉圆角）。
export function edgeLines(part: Part): OutputValue {
    const u = part.width / 2 - CORNER_R * part.height;
    return {
        type: "std::vector<Line2D>",
        value: [-1, 1].map((s) => ({
            p1_px: toImage(part, -u, (s * part.height) / 2),
            p2_px: toImage(part, u, (s * part.height) / 2),
            rms: 0.34,
            score: 0.98,
        })),
    };
}

function detection(
    className: string,
    confidence: number,
    center: { x: number; y: number },
    width: number,
    height: number,
    angleDeg: number,
) {
    return {
        class_id: 0,
        class_name: className,
        confidence,
        box: {
            kind: "rotated_rect",
            cx: center.x,
            cy: center.y,
            width,
            height,
            angle_deg: angleDeg,
        },
        mask: null,
    };
}

// 框住划痕的检测结果（旋转框，顺着划痕的方向）。
export function scratchDetection(part: Part, confidence: number): OutputValue {
    const u1 = SCRATCH.u1 * part.width;
    const v1 = SCRATCH.v1 * part.height;
    const u2 = SCRATCH.u2 * part.width;
    const v2 = SCRATCH.v2 * part.height;
    const length = Math.hypot(u2 - u1, v2 - v1);
    // 板子坐标里划痕的方向，换成图像上的角度（逆时针为正，v 朝下）。
    const angle = part.angle_deg - (Math.atan2(v2 - v1, u2 - u1) * 180) / Math.PI;
    return {
        type: "std::vector<Detection>",
        value: [
            detection(
                "scratch",
                confidence,
                toImage(part, (u1 + u2) / 2, (v1 + v2) / 2),
                length + 60,
                70,
                angle,
            ),
        ],
    };
}

export function labelDetection(part: Part, confidence: number): OutputValue {
    return {
        type: "std::vector<Detection>",
        value: [
            detection(
                "label",
                confidence,
                toImage(part, 0, 0),
                2 * LABEL.u * part.width + 24,
                2 * LABEL.v * part.height + 24,
                part.angle_deg,
            ),
        ],
    };
}

export interface MeasurementSpec {
    name: string;
    value: number;
    unit: string;
    lower: number | null;
    upper: number | null;
}

export function measurements(list: MeasurementSpec[]): OutputValue {
    return {
        type: "std::vector<Measurement>",
        value: list.map((m) => ({
            ...m,
            verdict:
                (m.lower === null || m.value >= m.lower) && (m.upper === null || m.value <= m.upper)
                    ? "pass"
                    : "fail",
        })),
    };
}
