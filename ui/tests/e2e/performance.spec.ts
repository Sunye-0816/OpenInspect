// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 性能：4 个工位，每个每秒 10 件，预览图长边 1024，跑 10 秒。每格画出的张数不少于收到的 80%，页面主线程
// 没有超过 200 毫秒的长任务；发完以后 2 秒内收完（页面跟得上，不会越积越多）。
// 预览图总按本机能订阅的最大尺寸 1024 发，不管页面实际订阅多大（1920×1080 四格时页面只要 704 左右），算是加重；
// 每件带位姿、两个圆和测量值，叠加的开销也算在内。结果写进测试输出目录的 performance.json。

import { writeFile } from "node:fs/promises";
import { expect, type Page, test } from "@playwright/test";
import { LOCAL_PREVIEW } from "../../src/live/subscription";
import { cycle, encodeImage, FakeStation } from "./fakeStation";
import { holeCircles, measurements, type Part, pose, previewSize, renderPart } from "./parts";

const STATIONS = ["s1", "s2", "s3", "s4"];
const FPS = 10;
const SECONDS = 10;
const VARIANTS = 4; // 每个工位轮流发几张位置不同的图
const SOURCE = { source_width: 4096, source_height: 3000, channels: 1 } as const; // 1200 万像素

interface Counts {
    id: string;
    received: number;
    drawn: number;
}

function counts(page: Page): Promise<Counts[]> {
    return page.evaluate(
        (ids) =>
            ids.map((id) => {
                const canvas = document.querySelector<HTMLCanvasElement>(
                    `[data-testid="station-${id}"] [data-testid="preview"]`,
                );
                return {
                    id,
                    received: Number(canvas?.dataset.received ?? 0),
                    drawn: Number(canvas?.dataset.drawn ?? 0),
                };
            }),
        STATIONS,
    );
}

function sleep(ms: number): Promise<void> {
    return new Promise((resolve) => setTimeout(resolve, Math.max(0, ms)));
}

test("性能：4 个工位、每个 10 帧/秒、预览图长边 1024，跑 10 秒", async ({ page }, testInfo) => {
    test.setTimeout(90_000);
    await page.setViewportSize({ width: 1920, height: 1080 });
    await page.addInitScript(() => {
        const w = window as unknown as { longTasks: number[] };
        w.longTasks = [];
        new PerformanceObserver((list) => {
            for (const entry of list.getEntries()) w.longTasks.push(entry.duration);
        }).observe({ type: "longtask", buffered: true });
    });

    // 图事先画好：画一张比发一张慢得多。
    const size = previewSize(SOURCE.source_width, SOURCE.source_height, LOCAL_PREVIEW.maxSide);
    expect(Math.max(size.width, size.height)).toBe(1024);
    const frames = STATIONS.map((_, s) =>
        Array.from({ length: VARIANTS }, (_, v) => {
            const part: Part = {
                ...SOURCE,
                cx: 1960 + 60 * v,
                cy: 1440 + 40 * s,
                width: 2600,
                height: 1500,
                angle_deg: -3 + 2 * v,
            };
            const { pixels, ...header } = renderPart(part, size.width, size.height, s * 10 + v);
            const outputs = {
                "locate.pose": pose(part),
                "holes.circles": holeCircles(part),
                "gauge.measurements": measurements([
                    {
                        name: "孔距",
                        value: 76.01 + 0.01 * v,
                        unit: "mm",
                        lower: 75.95,
                        upper: 76.05,
                    },
                ]),
            };
            return { header, pixels, outputs };
        }),
    );

    const fake = await FakeStation.start(STATIONS);
    try {
        await page.goto(fake.url());
        const { socket } = await fake.accept();
        await expect(page.getByTestId("connection")).toHaveText("已连接");

        // 各工位错开 25 毫秒，每 100 毫秒一件：先发结果，再发同一 seq 的预览图（同真服务）。
        const total = FPS * SECONDS;
        const start = Date.now() + 100;
        await Promise.all(
            STATIONS.map(async (id, s) => {
                for (let k = 0; k < total; k++) {
                    await sleep(
                        start + (s * 1000) / FPS / STATIONS.length + (k * 1000) / FPS - Date.now(),
                    );
                    const frame = frames[s]?.[k % VARIANTS];
                    if (frame === undefined) throw new Error("no frame");
                    const seq = k + 1;
                    socket.sendJson(cycle(id, seq, k % 9 === 4 ? "fail" : "pass", frame.outputs));
                    socket.sendBinary(
                        encodeImage({ station: id, seq, ...frame.header }, frame.pixels),
                    );
                }
            }),
        );
        const sentAt = Date.now();
        const atEnd = await counts(page);

        // 发完以后 2 秒内应该收完，最后一张也画出来。
        await expect
            .poll(async () => (await counts(page)).every((c) => c.received === total), {
                timeout: 2000,
            })
            .toBe(true);
        const drainMs = Date.now() - sentAt;
        await sleep(200);
        const result = await counts(page);
        const longTasks = await page.evaluate(
            () => (window as unknown as { longTasks: number[] }).longTasks,
        );

        const summary = {
            stations: STATIONS.length,
            fps: FPS,
            seconds: SECONDS,
            preview: size,
            sendSeconds: (sentAt - start) / 1000,
            receivedWhenSendingDone: atEnd.map((c) => c.received),
            drainMs,
            counts: result,
            longTasks: {
                count: longTasks.length,
                maxMs: Math.max(0, ...longTasks),
                totalMs: longTasks.reduce((a, b) => a + b, 0),
            },
        };
        await writeFile(testInfo.outputPath("performance.json"), JSON.stringify(summary, null, 2));
        console.log(`性能：${JSON.stringify(summary)}`);

        for (const c of result) {
            expect(c.received, c.id).toBe(total);
            expect(c.drawn, c.id).toBeGreaterThanOrEqual(0.8 * c.received);
        }
        expect(summary.longTasks.maxMs).toBeLessThanOrEqual(200);
    } finally {
        await fake.dispose();
    }
});
