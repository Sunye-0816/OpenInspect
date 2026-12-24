// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 用标注助手时的纯函数：给它看图的哪一块，点过哪些点。坐标都是原图的像素。

import type { LabelObject } from "../api/types";
import type { Size } from "./shapes";
import { toImage, type View } from "./view";

export type Rect = LabelObject["box"]; // 左、上、宽、高

// 还没收下的一个目标：点过的点（1 是目标上的，0 是不要的地方），或者拖出来的框。
export interface Prompt {
    region: Rect | null; // 助手看的是哪一块，null 是整张图
    points: readonly (readonly [number, number, 0 | 1])[];
    box: Rect | null;
}

// 模型不管看多大一块都先缩到约 1000 × 1000，放大了看轮廓才细。差不多整张图都看得见时为 null。
export function visibleRegion(view: View, box: Size, image: Size): Rect | null {
    const [x0, y0] = toImage(view, box, 0, 0);
    const [x1, y1] = toImage(view, box, box.width, box.height);
    const left = Math.max(Math.floor(x0), 0);
    const top = Math.max(Math.floor(y0), 0);
    const width = Math.min(Math.ceil(x1), image.width) - left;
    const height = Math.min(Math.ceil(y1), image.height) - top;
    if (!(width > 0 && height > 0)) return null;
    if (width * height > 0.8 * image.width * image.height) return null;
    return [left, top, width, height];
}

const whole = (region: Rect | null, image: Size): Rect =>
    region ?? [0, 0, image.width, image.height];

// 稍微挪了一点、缩放了一点，就接着用算好的那一块：没有显卡时换一块要等一两秒。
export function sameRegion(a: Rect | null, b: Rect | null, image: Size): boolean {
    const [ax, ay, aw, ah] = whole(a, image);
    const [bx, by, bw, bh] = whole(b, image);
    const near = (p: number, q: number, side: number) => Math.abs(p - q) <= side / 8;
    return (
        near(ax, bx, aw) &&
        near(ay, by, ah) &&
        near(ax + aw, bx + bw, aw) &&
        near(ay + ah, by + bh, ah)
    );
}

export function contains(region: Rect | null, target: Rect): boolean {
    if (region === null) return true;
    const [x, y, w, h] = region;
    const [tx, ty, tw, th] = target;
    return tx >= x && ty >= y && tx + tw <= x + w && ty + th <= y + h;
}

// 补点时画面可能已经挪开了：把新的点也包进来。
export function extendRegion(region: Rect | null, target: Rect, visible: Rect | null): Rect | null {
    if (contains(region, target) || region === null) return region;
    if (visible === null) return null;
    const left = Math.min(region[0], visible[0]);
    const top = Math.min(region[1], visible[1]);
    const right = Math.max(region[0] + region[2], visible[0] + visible[2]);
    const bottom = Math.max(region[1] + region[3], visible[1] + visible[3]);
    return [left, top, right - left, bottom - top];
}

// 助手要至少一个目标上的点，或者一个框。
export function askable(prompt: Prompt | null): prompt is Prompt {
    return prompt !== null && (prompt.box !== null || prompt.points.some((p) => p[2] === 1));
}

// 退回一步：先去掉最后一个点，没有点了去掉框。什么都没有了返回 null。
export function undoPrompt(prompt: Prompt): Prompt | null {
    const back =
        prompt.points.length > 0
            ? { ...prompt, points: prompt.points.slice(0, -1) }
            : { ...prompt, box: null };
    return back.points.length === 0 && back.box === null ? null : back;
}

// 两个外框重叠的部分占合起来的多少。
function overlap(a: Rect, b: Rect): number {
    const width = Math.min(a[0] + a[2], b[0] + b[2]) - Math.max(a[0], b[0]);
    const height = Math.min(a[1] + a[3], b[1] + b[3]) - Math.max(a[1], b[1]);
    if (width <= 0 || height <= 0) return 0;
    const both = width * height;
    return both / (a[2] * a[3] + b[2] * b[3] - both);
}

// 已经标过了，不再标一遍。
export function isMarked(box: Rect, objects: readonly LabelObject[]): boolean {
    return objects.some((o) => overlap(box, o.box) > 0.6);
}
