// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 每个工位的预览图：Worker 解码好的 ImageBitmap 先放着，浏览器下一次画页面时画到格子的画布上。
// 每个工位只留最新的一张：画不过来时还没画的那张直接释放（close），不排队，画面不会越来越落后。
// 画布的分辨率按格子的实际像素（设备像素）定，所有格子里最长的边告诉订阅（预览图的 max_side）。

import type { ImageHeader } from "./oiim";
import { type FrameScheduler, nextFrame } from "./stationLive";

export interface PreviewFrame {
    header: ImageHeader;
    bitmap: ImageBitmap;
}

interface Slot {
    pending: PreviewFrame | null; // 收到了、还没画的
    shown: PreviewFrame | null; // 画在画布上的；换画布、改大小时重画它
    canvas: HTMLCanvasElement | null;
    side: number; // 画布的长边（设备像素），没有画布时为 0
    received: number;
    drawn: number;
}

// 按比例缩放、居中画满画布（contain），四周留出的地方透明，露出画布的底色。
export function drawPreview(canvas: HTMLCanvasElement, frame: PreviewFrame | null): void {
    const ctx = canvas.getContext("2d");
    if (ctx === null) return;
    ctx.clearRect(0, 0, canvas.width, canvas.height);
    if (frame === null || canvas.width === 0 || canvas.height === 0) return;
    const { width, height } = frame.bitmap;
    if (width === 0 || height === 0) return;
    const scale = Math.min(canvas.width / width, canvas.height / height);
    const w = Math.round(width * scale);
    const h = Math.round(height * scale);
    ctx.drawImage(
        frame.bitmap,
        Math.floor((canvas.width - w) / 2),
        Math.floor((canvas.height - h) / 2),
        w,
        h,
    );
}

export class PreviewStore {
    private readonly slots = new Map<string, Slot>();
    private readonly sideListeners = new Set<(side: number) => void>();
    private readonly schedule: FrameScheduler;
    private scheduled = false;
    private longest = 0;

    constructor(schedule: FrameScheduler = nextFrame) {
        this.schedule = schedule;
    }

    // Worker 送来的一张。同一工位上一张还没画就扔掉它。
    push(header: ImageHeader, bitmap: ImageBitmap): void {
        const slot = this.slot(header.station);
        slot.pending?.bitmap.close();
        slot.pending = { header, bitmap };
        slot.received += 1;
        this.requestFrame();
    }

    // 格子的画布出现了（切回运行画面时也是）。返回的函数在画布不用了时调。
    attach(station: string, canvas: HTMLCanvasElement): () => void {
        const slot = this.slot(station);
        slot.canvas = canvas;
        drawPreview(canvas, slot.shown);
        this.markCounts(slot);
        if (slot.pending !== null) this.requestFrame();
        return () => {
            if (slot.canvas !== canvas) return;
            slot.canvas = null;
            this.setSide(slot, 0);
        };
    }

    // 画布的实际大小（设备像素）变了：改画布的分辨率，马上重画（改分辨率会清空画布）。
    resize(station: string, width: number, height: number): void {
        const slot = this.slots.get(station);
        const canvas = slot?.canvas ?? null;
        if (slot === undefined || canvas === null) return;
        if (canvas.width !== width || canvas.height !== height) {
            canvas.width = width;
            canvas.height = height;
            drawPreview(canvas, slot.shown);
        }
        this.setSide(slot, Math.max(width, height));
    }

    // 只留这些工位（换过工位文件），别的工位的图释放掉。
    retain(stations: readonly string[]): void {
        const keep = new Set(stations);
        for (const [id, slot] of this.slots) {
            if (keep.has(id) || slot.canvas !== null) continue;
            slot.pending?.bitmap.close();
            slot.shown?.bitmap.close();
            this.slots.delete(id);
        }
    }

    // 所有格子里画布最长的边（设备像素），没有格子时为 0。
    longestSide(): number {
        return this.longest;
    }

    onLongestSideChange(listener: (side: number) => void): () => void {
        this.sideListeners.add(listener);
        return () => {
            this.sideListeners.delete(listener);
        };
    }

    // 收到和画出的张数（画布的 data-received、data-drawn 也是这两个数，给端到端测试看）。
    counts(station: string): { received: number; drawn: number } {
        const slot = this.slots.get(station);
        return { received: slot?.received ?? 0, drawn: slot?.drawn ?? 0 };
    }

    private slot(station: string): Slot {
        let slot = this.slots.get(station);
        if (slot === undefined) {
            slot = { pending: null, shown: null, canvas: null, side: 0, received: 0, drawn: 0 };
            this.slots.set(station, slot);
        }
        return slot;
    }

    private requestFrame(): void {
        if (this.scheduled) return;
        this.scheduled = true;
        this.schedule(() => this.flush());
    }

    private flush(): void {
        this.scheduled = false;
        for (const slot of this.slots.values()) {
            const frame = slot.pending;
            if (frame === null || slot.canvas === null) continue;
            slot.pending = null;
            slot.shown?.bitmap.close();
            slot.shown = frame;
            slot.drawn += 1;
            drawPreview(slot.canvas, frame);
            this.markCounts(slot);
        }
    }

    private markCounts(slot: Slot): void {
        const canvas = slot.canvas;
        if (canvas === null) return;
        canvas.dataset.received = String(slot.received);
        canvas.dataset.drawn = String(slot.drawn);
        canvas.dataset.seq = slot.shown === null ? "" : String(slot.shown.header.seq);
    }

    private setSide(slot: Slot, side: number): void {
        slot.side = side;
        let longest = 0;
        for (const s of this.slots.values()) longest = Math.max(longest, s.side);
        if (longest === this.longest) return;
        this.longest = longest;
        for (const listener of this.sideListeners) listener(longest);
    }
}
