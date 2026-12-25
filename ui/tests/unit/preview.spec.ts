// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 预览图：订阅的计算，以及每一帧才画一次、只画最新一张的 PreviewStore。浏览器的“下一帧”换成手动的。

import { expect, test } from "@playwright/test";
import type { CycleMessage } from "../../src/live/messages";
import type { ImageHeader } from "../../src/live/oiim";
import { previewLayout, PreviewStore } from "../../src/live/previewStore";
import { isLocalClient, liveSubscription } from "../../src/live/subscription";
import { manualFrames } from "./frames";

test("本机的判断和服务一样：127.x、::1、::ffff:127.x", () => {
    for (const a of ["127.0.0.1", "127.1.2.3", "::1", "::ffff:127.0.0.1", "::FFFF:127.0.0.1"]) {
        expect(isLocalClient(a), a).toBe(true);
    }
    for (const a of ["192.168.1.50", "::ffff:192.168.1.50", "fe80::1", "128.0.0.1", ""]) {
        expect(isLocalClient(a), a).toBe(false);
    }
});

test("订阅：预览图按格子的像素往上取整到 64，本机最多 1024、每秒 10 张，别的电脑最多 640、每秒 4 张", () => {
    const base = { results: true, stats: true };
    expect(liveSubscription({ local: true, showPreview: true, previewSide: 422 })).toEqual({
        ...base,
        preview: { max_side: 448, max_fps: 10 },
    });
    expect(liveSubscription({ local: true, showPreview: true, previewSide: 1564 })).toEqual({
        ...base,
        preview: { max_side: 1024, max_fps: 10 },
    });
    expect(liveSubscription({ local: false, showPreview: true, previewSide: 1564 })).toEqual({
        ...base,
        preview: { max_side: 640, max_fps: 4 },
    });
    expect(liveSubscription({ local: false, showPreview: true, previewSide: 3 })).toEqual({
        ...base,
        preview: { max_side: 64, max_fps: 4 },
    });
    // 不在运行画面、页面看不见、还没排好版：只要结果和统计。
    expect(liveSubscription({ local: true, showPreview: false, previewSide: 800 })).toEqual(base);
    expect(liveSubscription({ local: true, showPreview: true, previewSide: 0 })).toEqual(base);
});

// 测试用的画布和 ImageBitmap：只记下画了哪张图、描了几笔、哪些图被释放了。
class FakeBitmap {
    readonly width = 4;
    readonly height = 3;
    readonly seq: number;
    closed = false;
    constructor(seq: number) {
        this.seq = seq;
    }
    close() {
        this.closed = true;
    }
}

function fakeCanvas() {
    const drawn: number[] = [];
    const strokes = { count: 0 };
    const noop = () => undefined;
    const ctx = {
        canvas: { width: 300, height: 150 },
        clearRect: noop,
        drawImage: (bitmap: FakeBitmap) => drawn.push(bitmap.seq),
        save: noop,
        restore: noop,
        beginPath: noop,
        moveTo: noop,
        lineTo: noop,
        closePath: noop,
        ellipse: noop,
        fillRect: noop,
        fillText: noop,
        measureText: () => ({ width: 10 }),
        stroke: () => strokes.count++,
    };
    const canvas = {
        width: 300,
        height: 150,
        clientWidth: 300,
        dataset: {} as Record<string, string>,
        getContext: () => ctx,
    };
    return {
        canvas: canvas as unknown as HTMLCanvasElement,
        drawn,
        strokes,
        dataset: canvas.dataset,
    };
}

function header(station: string, seq: number): ImageHeader {
    return {
        type: "preview",
        station,
        seq,
        frame_id: seq,
        x: 0,
        y: 0,
        width: 4,
        height: 3,
        channels: 1,
        depth: "u8",
        source_width: 4,
        source_height: 3,
    };
}

test("预览图：画不过来时只画最新的一张，跳过的立即释放，不排队", () => {
    const frames = manualFrames();
    const store = new PreviewStore(frames.schedule);
    const { canvas, drawn, dataset } = fakeCanvas();
    const detach = store.attach("top", canvas);

    const bitmaps = [1, 2, 3].map((seq) => new FakeBitmap(seq));
    for (const b of bitmaps) store.push(header("top", b.seq), b as unknown as ImageBitmap);
    expect(bitmaps.map((b) => b.closed)).toEqual([true, true, false]);
    expect(frames.waiting).toBe(1);
    frames.flush();
    expect(drawn).toEqual([3]);
    expect(store.counts("top")).toEqual({ received: 3, drawn: 1 });
    expect(dataset).toEqual({ received: "3", drawn: "1", seq: "3" });

    // 下一张画上以后，上一张才释放。
    const next = new FakeBitmap(4);
    store.push(header("top", 4), next as unknown as ImageBitmap);
    frames.flush();
    expect(bitmaps[2]?.closed).toBe(true);
    expect(next.closed).toBe(false);

    // 改大小（改分辨率会清空画布）马上重画现在这张。
    store.resize("top", 640, 480);
    expect(canvas.width).toBe(640);
    expect(drawn).toEqual([3, 4, 4]);
    detach();
});

test("预览图：没有画布时攒着最新的一张，画布出现了再画；最长的边告诉订阅", () => {
    const frames = manualFrames();
    const store = new PreviewStore(frames.schedule);
    const sides: number[] = [];
    store.onLongestSideChange((side) => sides.push(side));

    const early = new FakeBitmap(1);
    store.push(header("side", 1), early as unknown as ImageBitmap);
    frames.flush();
    expect(store.counts("side")).toEqual({ received: 1, drawn: 0 });

    const top = fakeCanvas();
    const side = fakeCanvas();
    const detachTop = store.attach("top", top.canvas);
    const detachSide = store.attach("side", side.canvas);
    frames.flush();
    expect(side.drawn).toEqual([1]);

    store.resize("top", 400, 300);
    store.resize("side", 500, 200);
    store.resize("side", 500, 200); // 没变，不通知
    detachSide();
    detachTop();
    expect(sides).toEqual([400, 500, 400, 0]);

    // 工位文件里没有了的工位：图释放掉。
    store.retain(["top"]);
    expect(early.closed).toBe(true);
    expect(store.counts("side")).toEqual({ received: 0, drawn: 0 });
});

test("预览图：按同一 seq 的结果画叠加，别的件的结果不画上去", () => {
    const frames = manualFrames();
    const store = new PreviewStore(frames.schedule);
    const { canvas, strokes } = fakeCanvas();
    store.attach("top", canvas);
    const pose = { type: "Pose2D", value: { x_px: 2, y_px: 1, angle_deg: 0 } };
    const cycle = (seq: number): CycleMessage => ({
        type: "cycle",
        time: "2026-12-11T09:00:00.000+08:00",
        station: "top",
        seq,
        frame_id: seq,
        part_id: null,
        trigger_id: null,
        outcome: "pass",
        error: null,
        flow_ms: 1,
        latency_ms: 1,
        outputs: { "locate.pose": pose },
    });

    store.addCycle(cycle(4));
    store.push(header("top", 5), new FakeBitmap(5) as unknown as ImageBitmap);
    frames.flush();
    expect(strokes.count).toBe(0); // 第 5 件没有结果

    store.addCycle(cycle(6));
    store.push(header("top", 6), new FakeBitmap(6) as unknown as ImageBitmap);
    frames.flush();
    expect(strokes.count).toBe(2); // 十字描两遍：深色的底和颜色

    // 只留最近 16 件的结果。
    for (let seq = 7; seq <= 30; seq++) store.addCycle(cycle(seq));
    store.push(header("top", 8), new FakeBitmap(8) as unknown as ImageBitmap);
    frames.flush();
    expect(strokes.count).toBe(2);
});

test("10：原图坐标到画布坐标的换算按整数缩小倍数 k，不被末块拉偏", () => {
    // 8191 × 8 按 max_side=4096 缩小 2 倍得 4096 × 4；画在 4096 × 4 画布上 1:1 显示时，
    // 1 个原图像素占 0.5 画布像素，第 8189 列（缩小图第 4094 列中心）落在 4094.5。
    const layout = previewLayout(4096, 4, {
        type: "image",
        width: 4096,
        height: 4,
        source_width: 8191,
        source_height: 8,
    });
    expect(layout).toEqual({ x: 0, y: 0, w: 4096, h: 4, scaleX: 0.5, scaleY: 0.5 });
    expect(layout!.x + (8188.5 + 0.5) * layout!.scaleX).toBe(4094.5);

    // 4097 × 128 缩小 2 倍得 2049 × 64，画在 2049 × 64 上：原图边界 4095 落在 2047.5。
    const odd = previewLayout(2049, 64, {
        type: "preview",
        width: 2049,
        height: 64,
        source_width: 4097,
        source_height: 128,
    });
    expect(odd).toEqual({ x: 0, y: 0, w: 2049, h: 64, scaleX: 0.5, scaleY: 0.5 });
    expect(odd!.x + 4095 * odd!.scaleX).toBe(2047.5);
});

test("整件齐了再换图，叠加只画在对应输入上", () => {
    const frames = manualFrames(),
        store = new PreviewStore(frames.schedule);
    const top = fakeCanvas(),
        side = fakeCanvas();
    store.attach("box/top", top.canvas);
    store.attach("box/side", side.canvas);
    const pose = { type: "Pose2D", value: { x_px: 2, y_px: 1, angle_deg: 0 } };
    const cycle = (seq: number) =>
        store.addCycle({
            type: "cycle",
            time: "",
            station: "box",
            seq,
            frame_id: seq,
            part_id: null,
            trigger_id: null,
            outcome: "pass",
            error: null,
            flow_ms: 1,
            latency_ms: 1,
            images: ["top", "side"].map((input) => ({
                input,
                width: 4,
                height: 3,
                offset_ms: 0,
                frame_id: seq,
                channels: 1,
                depth: "u8",
            })),
            outputs: { p: { ...pose, input: "side" }, mixed: { ...pose, input: null } },
        });
    const send = (input: string, seq: number) => {
        const b = new FakeBitmap(seq);
        store.push({ ...header("box", seq), input }, b as unknown as ImageBitmap);
        return b;
    };
    cycle(1);
    const first = send("top", 1);
    cycle(2);
    send("side", 2);
    frames.flush();
    expect(top.drawn).toEqual([]);
    expect(side.drawn).toEqual([]);
    send("top", 2);
    frames.flush();
    expect(first.closed).toBe(true);
    expect(send("side", 1).closed).toBe(true);
    expect(top.drawn).toEqual([2]);
    expect(side.drawn).toEqual([2]);
    expect(top.strokes.count).toBe(0);
    expect(side.strokes.count).toBe(2);
});
