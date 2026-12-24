// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 标注页看图的位置。没自己缩放、挪动过时适应窗口，窗口变了跟着变；换一张图从头来。

import { useCallback, useMemo, useRef, useState } from "react";
import type { Size } from "./shapes";
import { fitView, panBy, type View, zoomAt } from "./view";

export interface CanvasView {
    view: View;
    box: Size; // 画布在屏幕上的大小，CSS 像素
    setBox(box: Size): void;
    fit(): void;
    // 放大 factor 倍；不给 at 时按画面中心。
    zoom(factor: number, at?: [number, number]): void;
    pan(dx: number, dy: number): void;
}

const NO_SIZE: Size = { width: 1, height: 1 };

export function useCanvasView(image: Size | null): CanvasView {
    const size = image ?? NO_SIZE;
    const [box, setBox] = useState<Size>(NO_SIZE);
    const [moved, setMoved] = useState<{ image: Size; view: View } | null>(null);
    const view = useMemo(
        () => (moved !== null && moved.image === size ? moved.view : fitView(size, box)),
        [moved, size, box],
    );
    // 一帧里来好几个滚轮、拖动事件时，按上一个改完的再改。
    const latest = useRef({ view, size, box });
    latest.current = { view, size, box };
    const change = useCallback((update: (v: View, image: Size, box: Size) => View) => {
        const now = latest.current;
        const next = update(now.view, now.size, now.box);
        latest.current = { ...now, view: next };
        setMoved({ image: now.size, view: next });
    }, []);
    const fit = useCallback(() => setMoved(null), []);
    const zoom = useCallback(
        (factor: number, at?: [number, number]) =>
            change((v, image, b) =>
                zoomAt(v, image, b, factor, at?.[0] ?? b.width / 2, at?.[1] ?? b.height / 2),
            ),
        [change],
    );
    const pan = useCallback(
        (dx: number, dy: number) => change((v, image, b) => panBy(v, image, b, dx, dy)),
        [change],
    );
    return { view, box, setBox, fit, zoom, pan };
}
