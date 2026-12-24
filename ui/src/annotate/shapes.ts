// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 标注页改目标用的纯函数：点中了哪个、拖动、改轮廓。坐标都是原图的像素，留两位小数，和服务存的一样。

import type { LabelObject } from "../api/types";

export interface Size {
    width: number;
    height: number;
}

// 能拖的点。框是四个角和四条边的中间：sx、sy 是它管左（-1）、右（1）还是都不管（0），上下同理。
// 轮廓是每个顶点，和两个顶点中间的点（拖它就多一个顶点，middle）。
export type Handle = { x: number; y: number } & (
    | { kind: "box"; sx: -1 | 0 | 1; sy: -1 | 0 | 1 }
    | { kind: "vertex" | "middle"; polygon: number; index: number }
);

function clean(v: number, limit: number): number {
    return Math.round(Math.min(Math.max(v, 0), limit) * 100) / 100;
}

// 按多边形的外框算 box；没有面积时返回 null。
function outline(classId: number, polygons: number[][]): LabelObject | null {
    let [left, top, right, bottom] = [Infinity, Infinity, -Infinity, -Infinity];
    for (const flat of polygons) {
        for (let i = 0; i + 1 < flat.length; i += 2) {
            const [x, y] = [flat[i]!, flat[i + 1]!];
            left = Math.min(left, x);
            right = Math.max(right, x);
            top = Math.min(top, y);
            bottom = Math.max(bottom, y);
        }
    }
    if (!(right > left && bottom > top)) return null;
    const box = [left, top, clean(right - left, Infinity), clean(bottom - top, Infinity)];
    return { class_id: classId, box: box as LabelObject["box"], polygons };
}

// 两个对角画出来的框；裁到图里，没有面积时返回 null。
export function makeBox(
    classId: number,
    a: readonly [number, number],
    b: readonly [number, number],
    size: Size,
): LabelObject | null {
    const x = [clean(a[0], size.width), clean(b[0], size.width)].sort((m, n) => m - n);
    const y = [clean(a[1], size.height), clean(b[1], size.height)].sort((m, n) => m - n);
    const object = outline(classId, [[x[0]!, y[0]!, x[1]!, y[1]!]]);
    return object === null ? null : { ...object, polygons: [] };
}

// 点出来的轮廓：连着两个一样的点（双击收尾）只留一个，不到 3 个点、没有面积时返回 null。
export function makePolygon(
    classId: number,
    points: readonly number[],
    size: Size,
): LabelObject | null {
    const flat: number[] = [];
    for (let i = 0; i + 1 < points.length; i += 2) {
        const x = clean(points[i]!, size.width);
        const y = clean(points[i + 1]!, size.height);
        if (x !== flat.at(-2) || y !== flat.at(-1)) flat.push(x, y);
    }
    if (flat.length > 2 && flat[0] === flat.at(-2) && flat[1] === flat.at(-1)) flat.splice(-2);
    return flat.length < 6 ? null : outline(classId, [flat]);
}

// 整个挪动，碰到图的边就停。
export function moveObject(o: LabelObject, dx: number, dy: number, size: Size): LabelObject {
    const [left, top, width, height] = o.box;
    const mx = Math.min(Math.max(dx, -left), size.width - left - width);
    const my = Math.min(Math.max(dy, -top), size.height - top - height);
    if (o.polygons.length === 0) {
        const to = [clean(left + mx, size.width), clean(top + my, size.height)] as const;
        return { ...o, box: [to[0], to[1], width, height] };
    }
    const polygons = o.polygons.map((flat) =>
        flat.map((v, i) => (i % 2 === 0 ? clean(v + mx, size.width) : clean(v + my, size.height))),
    );
    return outline(o.class_id, polygons) ?? o;
}

export function handlesOf(o: LabelObject): Handle[] {
    const handles: Handle[] = [];
    const [left, top, width, height] = o.box;
    if (o.polygons.length === 0) {
        for (const sy of [-1, 0, 1] as const) {
            for (const sx of [-1, 0, 1] as const) {
                if (sx === 0 && sy === 0) continue;
                const x = left + ((sx + 1) / 2) * width;
                const y = top + ((sy + 1) / 2) * height;
                handles.push({ kind: "box", x, y, sx, sy });
            }
        }
        return handles;
    }
    o.polygons.forEach((flat, polygon) => {
        for (let i = 0; i + 1 < flat.length; i += 2) {
            const [x, y] = [flat[i]!, flat[i + 1]!];
            const next = (i + 2) % flat.length;
            const index = i / 2;
            handles.push({ kind: "vertex", x, y, polygon, index });
            const [mx, my] = [(x + flat[next]!) / 2, (y + flat[next + 1]!) / 2];
            handles.push({ kind: "middle", x: mx, y: my, polygon, index });
        }
    });
    return handles;
}

// 把一个能拖的点拖到 (x, y)。拖成没有面积时返回原来的。
export function dragHandle(
    o: LabelObject,
    handle: Handle,
    x: number,
    y: number,
    size: Size,
): LabelObject {
    if (handle.kind === "box") {
        const [left, top, width, height] = o.box;
        const a: [number, number] = [left, top];
        const b: [number, number] = [left + width, top + height];
        if (handle.sx === -1) a[0] = x;
        if (handle.sx === 1) b[0] = x;
        if (handle.sy === -1) a[1] = y;
        if (handle.sy === 1) b[1] = y;
        return makeBox(o.class_id, a, b, size) ?? o;
    }
    const polygons = o.polygons.map((flat, i) => {
        if (i !== handle.polygon) return flat;
        const point = [clean(x, size.width), clean(y, size.height)];
        const at = handle.kind === "vertex" ? handle.index * 2 : handle.index * 2 + 2;
        return [
            ...flat.slice(0, at),
            ...point,
            ...flat.slice(handle.kind === "vertex" ? at + 2 : at),
        ];
    });
    return outline(o.class_id, polygons) ?? o;
}

// 去掉一个顶点；只剩 3 个点、去掉就没有面积的不去。
export function removeVertex(o: LabelObject, polygon: number, index: number): LabelObject {
    const flat = o.polygons[polygon];
    if (flat === undefined || flat.length <= 6) return o;
    const polygons = o.polygons.map((p, i) =>
        i === polygon ? p.filter((_, k) => k >> 1 !== index) : p,
    );
    return outline(o.class_id, polygons) ?? o;
}

function inPolygon(flat: readonly number[], x: number, y: number): boolean {
    let inside = false;
    for (let i = 0, j = flat.length - 2; i < flat.length; j = i, i += 2) {
        const [xi, yi, xj, yj] = [flat[i]!, flat[i + 1]!, flat[j]!, flat[j + 1]!];
        if (yi > y !== yj > y && x < ((xj - xi) * (y - yi)) / (yj - yi) + xi) inside = !inside;
    }
    return inside;
}

// 点中了哪个目标：好几个叠着时取最小的，大的盖不住小的。margin 是框外还算点中的距离。没点中时为 -1。
export function pickObject(
    objects: readonly LabelObject[],
    x: number,
    y: number,
    margin = 0,
): number {
    let found = -1;
    let smallest = Infinity;
    objects.forEach((o, i) => {
        const [left, top, width, height] = o.box;
        const near =
            x >= left - margin &&
            x <= left + width + margin &&
            y >= top - margin &&
            y <= top + height + margin;
        // 很小的目标不好点中，外框里都算。
        const small = width <= 4 * margin || height <= 4 * margin;
        const hit =
            near &&
            (o.polygons.length === 0 || small || o.polygons.some((flat) => inPolygon(flat, x, y)));
        if (hit && width * height <= smallest) {
            smallest = width * height;
            found = i;
        }
    });
    return found;
}

// 离 (x, y) 最近、不超过 distance 的点；顶点和中间的点一样近时取顶点。
export function pickHandle(
    handles: readonly Handle[],
    x: number,
    y: number,
    distance: number,
): Handle | null {
    let found: Handle | null = null;
    let nearest = distance;
    for (const h of handles) {
        const d = Math.hypot(h.x - x, h.y - y) + (h.kind === "middle" ? distance / 4 : 0);
        if (d <= nearest) {
            nearest = d;
            found = h;
        }
    }
    return found;
}
