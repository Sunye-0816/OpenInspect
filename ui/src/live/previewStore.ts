// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 每个工位的预览图：Worker 解码好的 ImageBitmap 先放着，浏览器下一次画页面时画到格子的画布上，
// 同一 seq 的结果（cycle 消息在预览图之前到）画在图上面。每个工位只留最新的一张：画不过来时还没画的那张
// 直接释放（close），不排队，画面不会越来越落后。
// 画布的分辨率按格子的实际像素（设备像素）定，所有格子里最长的边告诉订阅（预览图的 max_side）。

import type { CycleMessage, OutputValue } from "./messages";
import { downscaleFactor, type ImageHeader } from "./oiim";
import { drawShapes, overlayShapes, type Shape } from "./overlay";
import { type FrameScheduler, nextFrame } from "./stationLive";

// 画在画布上的一张图和图上的结果。图是解码好的 ImageBitmap，或者放着像素的画布（试跑面板）。
export interface PreviewImage {
    header: ImageHeader;
    bitmap: CanvasImageSource & { width: number; height: number };
    shapes?: readonly Shape[];
}

export interface PreviewFrame extends PreviewImage {
    bitmap: ImageBitmap;
    shapes?: Shape[]; // 画上去的结果，第一次画时按同一 seq 的输出算好
}

// 每个工位留最近几件的输出，等它们的预览图来了按 seq 找。预览图降帧时中间几件没有图，留多一点。
const KEEP_CYCLES = 16;

interface Slot {
    pending: PreviewFrame | null; // 收到了、还没画的
    shown: PreviewFrame | null; // 画在画布上的；换画布、改大小时重画它
    canvas: HTMLCanvasElement | null;
    side: number; // 画布的长边（设备像素），没有画布时为 0
    received: number;
    drawn: number;
    outputs: Map<number, Readonly<Record<string, OutputValue>>>; // 按 seq，最近 KEEP_CYCLES 件
}

export interface PreviewLayout {
    x: number;
    y: number;
    w: number;
    h: number;
    scaleX: number;
    scaleY: number;
}

// 算图在画布上的位置和原图坐标到画布坐标的比例。
// 服务按整数倍 k 缩小（最右/最下可能不满 k 像素），1 个缩小图像素盖 k 个原图像素，因此比例是 w / (width * k)。
export function previewLayout(
    canvasWidth: number,
    canvasHeight: number,
    header: Pick<ImageHeader, "type" | "width" | "height" | "source_width" | "source_height">,
): PreviewLayout | null {
    const { width, height } = header;
    if (canvasWidth <= 0 || canvasHeight <= 0 || width <= 0 || height <= 0) return null;
    const scale = Math.min(canvasWidth / width, canvasHeight / height);
    const w = Math.round(width * scale);
    const h = Math.round(height * scale);
    const x = Math.floor((canvasWidth - w) / 2);
    const y = Math.floor((canvasHeight - h) / 2);
    const factor = downscaleFactor(header);
    return { x, y, w, h, scaleX: w / (width * factor), scaleY: h / (height * factor) };
}

// 按比例缩放、居中画满画布（contain），四周留出的地方透明，露出画布的底色。再把结果按原图坐标画在上面。
export function drawPreview(canvas: HTMLCanvasElement, frame: PreviewImage | null): void {
    const ctx = canvas.getContext("2d");
    if (ctx === null) return;
    ctx.clearRect(0, 0, canvas.width, canvas.height);
    if (frame === null) return;
    const { width, height } = frame.bitmap;
    const layout = previewLayout(canvas.width, canvas.height, { ...frame.header, width, height });
    if (layout === null) return;
    ctx.drawImage(frame.bitmap, layout.x, layout.y, layout.w, layout.h);
    const { source_width: sw, source_height: sh } = frame.header;
    if (frame.shapes === undefined || sw <= 0 || sh <= 0) return;
    // 画布像素和屏幕像素之比：线宽、字的大小按屏幕像素定。
    const ratio = canvas.clientWidth > 0 ? canvas.width / canvas.clientWidth : 1;
    drawShapes(
        ctx,
        frame.shapes,
        { x: layout.x, y: layout.y, scaleX: layout.scaleX, scaleY: layout.scaleY },
        ratio,
    );
}

// 一台相机的画布的键。一台相机的工位没有 input，就是工位 ID。
export function cameraKey(station: string, input?: string) {
    return input === undefined ? station : station + "/" + input;
}

// 画在这台相机图上的输出。不传 input（一台相机的工位）时全要；算不出是哪台的（null）都不画。
export function cameraOutputs(outputs: CycleMessage["outputs"], input?: string) {
    return input === undefined
        ? outputs
        : Object.fromEntries(Object.entries(outputs).filter(([, o]) => o.input === input));
}

// 一件的预览图。inputs 的几张都到齐才一起换上去。
interface Part {
    inputs: string[];
    received: Map<string, PreviewFrame>;
}

export class PreviewStore {
    private readonly parts = new Map<string, Map<number, Part>>();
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
        const { station, input, seq } = header;
        if (input === undefined) {
            this.enqueue(station, header, bitmap);
            return;
        }
        const list = this.parts.get(station);
        const part = list?.get(seq);
        if (!list || !part || !part.inputs.includes(input)) {
            bitmap.close();
            return;
        }
        part.received.get(input)?.bitmap.close();
        part.received.set(input, { header, bitmap });
        if (part.received.size !== part.inputs.length) return;
        // 所有画布的 pending 同步更新，下一次动画帧一起画。
        for (const [name, image] of part.received)
            this.enqueue(cameraKey(station, name), image.header, image.bitmap);
        part.received.clear();
        for (const [id, old] of list)
            if (id <= seq) {
                this.release(old);
                list.delete(id);
            }
    }

    private release(part: Part) {
        for (const frame of part.received.values()) frame.bitmap.close();
    }
    resetParts(): void {
        for (const list of this.parts.values())
            for (const part of list.values()) this.release(part);
        this.parts.clear();
    }

    private enqueue(key: string, header: ImageHeader, bitmap: ImageBitmap) {
        const slot = this.slot(key);
        slot.pending?.bitmap.close();
        slot.pending = { header, bitmap };
        slot.received += 1;
        this.requestFrame();
    }

    // 一件的结果。它的预览图（如果有）随后才到。
    addCycle(m: CycleMessage): void {
        if (!m.images?.length) {
            this.remember(m.station, m);
            return;
        }
        const list = this.parts.get(m.station) ?? new Map<number, Part>();
        this.parts.set(m.station, list);
        const prev = list.get(m.seq);
        if (prev) this.release(prev);
        const inputs = m.images.map((img) => img.input);
        list.set(m.seq, { inputs, received: new Map() });
        for (const [id, old] of list) {
            if (list.size <= KEEP_CYCLES) break;
            this.release(old);
            list.delete(id);
        }
        for (const input of inputs) this.remember(cameraKey(m.station, input), m, input);
    }

    private remember(key: string, m: CycleMessage, input?: string) {
        const outputs = this.slot(key).outputs;
        outputs.set(m.seq, cameraOutputs(m.outputs, input));
        for (const seq of outputs.keys()) {
            if (outputs.size <= KEEP_CYCLES) break;
            outputs.delete(seq);
        }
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
        for (const [id, list] of this.parts)
            if (!keep.has(id)) {
                for (const part of list.values()) this.release(part);
                this.parts.delete(id);
            }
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
            slot = {
                pending: null,
                shown: null,
                canvas: null,
                side: 0,
                received: 0,
                drawn: 0,
                outputs: new Map(),
            };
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
            frame.shapes = overlayShapes(slot.outputs.get(frame.header.seq) ?? {});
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
