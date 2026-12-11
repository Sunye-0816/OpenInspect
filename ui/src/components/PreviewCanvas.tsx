// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 一个工位的预览图。画布绝对定位铺满外面的框，框的大小只由格子决定，画布的分辨率再跟着框走
// （按设备像素），两者不会互相撑大。画什么、什么时候画由 PreviewStore 管。

import { useEffect, useRef } from "react";
import type { PreviewStore } from "../live/previewStore";

interface Props {
    station: string;
    store: PreviewStore;
}

export function PreviewCanvas({ station, store }: Props) {
    const boxRef = useRef<HTMLDivElement>(null);
    const canvasRef = useRef<HTMLCanvasElement>(null);

    useEffect(() => {
        const box = boxRef.current;
        const canvas = canvasRef.current;
        if (box === null || canvas === null) return;
        const detach = store.attach(station, canvas);
        const observer = new ResizeObserver((entries) => {
            const entry = entries[entries.length - 1];
            if (entry === undefined) return;
            const device = entry.devicePixelContentBoxSize?.[0];
            const width =
                device?.inlineSize ?? Math.round(entry.contentRect.width * devicePixelRatio);
            const height =
                device?.blockSize ?? Math.round(entry.contentRect.height * devicePixelRatio);
            store.resize(station, width, height);
        });
        try {
            observer.observe(box, { box: "device-pixel-content-box" });
        } catch {
            observer.observe(box); // 不支持按设备像素观察的浏览器
        }
        return () => {
            observer.disconnect();
            detach();
        };
    }, [station, store]);

    return (
        <div className="preview" ref={boxRef}>
            <canvas ref={canvasRef} data-testid="preview" />
        </div>
    );
}
