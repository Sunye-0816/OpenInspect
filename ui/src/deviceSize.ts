// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 盯着一个框的实际大小（设备像素），变了告诉 onSize：画布的分辨率跟着框走，高分屏上也清楚。
// 返回的函数在不用了时调。

export function observeDeviceSize(
    box: Element,
    onSize: (width: number, height: number) => void,
): () => void {
    const observer = new ResizeObserver((entries) => {
        const entry = entries[entries.length - 1];
        if (entry === undefined) return;
        const device = entry.devicePixelContentBoxSize?.[0];
        const width = device?.inlineSize ?? Math.round(entry.contentRect.width * devicePixelRatio);
        const height = device?.blockSize ?? Math.round(entry.contentRect.height * devicePixelRatio);
        onSize(width, height);
    });
    try {
        observer.observe(box, { box: "device-pixel-content-box" });
    } catch {
        observer.observe(box); // 不支持按设备像素观察的浏览器
    }
    return () => observer.disconnect();
}
