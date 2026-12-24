// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 标注页看图的位置：缩放、挪动，屏幕上的点和原图坐标互相换算。屏幕上的都是 CSS 像素。

import type { Size } from "./shapes";

// zoom 是一个原图像素占多少个屏幕像素，(cx, cy) 是画面中心对着的原图坐标。
export interface View {
    zoom: number;
    cx: number;
    cy: number;
}

const MAX_ZOOM = 40;

export function fitView(image: Size, box: Size): View {
    const zoom = Math.min(box.width / image.width, box.height / image.height);
    // 留一点边，贴着图边的目标也好画。
    return { zoom: zoom > 0 ? zoom * 0.96 : 1, cx: image.width / 2, cy: image.height / 2 };
}

// 缩放不出范围，画面中心不出图。
function settle(view: View, image: Size, box: Size): View {
    const fit = fitView(image, box).zoom;
    const inside = (v: number, limit: number) => Math.min(Math.max(v, 0), limit);
    return {
        zoom: Math.min(Math.max(view.zoom, Math.min(fit / 2, 1)), Math.max(fit, MAX_ZOOM)),
        cx: inside(view.cx, image.width),
        cy: inside(view.cy, image.height),
    };
}

export function toImage(view: View, box: Size, x: number, y: number): [number, number] {
    return [view.cx + (x - box.width / 2) / view.zoom, view.cy + (y - box.height / 2) / view.zoom];
}

export function toScreen(view: View, box: Size, x: number, y: number): [number, number] {
    return [box.width / 2 + (x - view.cx) * view.zoom, box.height / 2 + (y - view.cy) * view.zoom];
}

// 放大 factor 倍，屏幕上 (x, y) 对着的那一点不动。
export function zoomAt(
    view: View,
    image: Size,
    box: Size,
    factor: number,
    x: number,
    y: number,
): View {
    const { zoom } = settle({ ...view, zoom: view.zoom * factor }, image, box);
    const [px, py] = toImage(view, box, x, y);
    const cx = px - (x - box.width / 2) / zoom;
    const cy = py - (y - box.height / 2) / zoom;
    return settle({ zoom, cx, cy }, image, box);
}

// 画面跟着手挪 (dx, dy)。
export function panBy(view: View, image: Size, box: Size, dx: number, dy: number): View {
    const moved = { ...view, cx: view.cx - dx / view.zoom, cy: view.cy - dy / view.zoom };
    return settle(moved, image, box);
}
