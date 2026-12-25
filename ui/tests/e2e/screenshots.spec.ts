// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 运行画面的截图：1366×768 和 1920×1080 下 1、2、4、6 个工位。判定、相机状态、计数、输出和叠加都是固定的，
// 用合成的零件图（parts.ts），截图存进测试的输出目录（CI 上传为 ui-test-results）。同时检查整页不出滚动条、
// 格子里的东西没有被裁掉。预览图的尺寸按页面订阅的 max_side 和服务的缩小规则算，同真服务发来的一样。

import { expect, type Page, test } from "@playwright/test";
import type { StationStateName, StationStats } from "../../src/api/types";
import type { CycleMessage, OutputValue } from "../../src/live/messages";
import {
    cycle,
    encodeImage,
    type FakeSocket,
    FakeStation,
    type Hello,
    opcuaState,
    stats,
} from "./fakeStation";
import {
    edgeLines,
    holeCircles,
    labelDetection,
    measurements,
    type Part,
    pose,
    previewSize,
    renderPart,
    scratchDetection,
} from "./parts";

interface Scene {
    id: string;
    part: Part;
    outcome: CycleMessage["outcome"];
    outputs: Record<string, OutputValue>;
    error?: string;
    state?: StationStateName;
    cameraMessage?: string;
    total: Partial<StationStats>;
    interval: Partial<StationStats>; // 上一秒
}

const MONO_5MP = { source_width: 2448, source_height: 2048, channels: 1 } as const;
const COLOR_2MP = { source_width: 1920, source_height: 1200, channels: 3 } as const;

function timing(p95: number) {
    return { mean: p95 * 0.82, p50: p95 * 0.8, p95, max: p95 * 1.3 };
}

// 正常节拍（每秒 10 件左右）时上一秒的统计。
function busy(flowP95: number, latencyP95: number, passCount = 10): Partial<StationStats> {
    return {
        elapsed_sec: 1,
        cycles: 10,
        pass_count: passCount,
        fail_count: 10 - passCount,
        timing_count: 10,
        flow_ms: timing(flowP95),
        latency_ms: timing(latencyP95),
        rate_per_sec: 9.9,
    };
}

const TOP: Part = { ...MONO_5MP, cx: 1236, cy: 1010, width: 1560, height: 900, angle_deg: 2.4 };
const SIDE: Part = {
    ...MONO_5MP,
    cx: 1200,
    cy: 1050,
    width: 1520,
    height: 880,
    angle_deg: -1.2,
    scratch: true,
};
const LABEL: Part = {
    ...COLOR_2MP,
    cx: 980,
    cy: 590,
    width: 1240,
    height: 700,
    angle_deg: -0.8,
    label: true,
};
const BOTTOM: Part = { ...MONO_5MP, cx: 1580, cy: 1330, width: 1560, height: 900, angle_deg: 14 };
const CONNECTOR: Part = {
    ...MONO_5MP,
    cx: 1210,
    cy: 1000,
    width: 1480,
    height: 860,
    angle_deg: 0.6,
};
const PINS: Part = {
    source_width: 2048,
    source_height: 1536,
    channels: 1,
    cx: 1030,
    cy: 760,
    width: 1300,
    height: 760,
    angle_deg: -3.1,
};

// 6 个工位各是一种情况：OK、NG（划痕和超差）、彩色相机、流程出错、相机重连中、没有判定。
const SCENES: Scene[] = [
    {
        id: "top",
        part: TOP,
        outcome: "pass",
        outputs: {
            "locate.pose": pose(TOP),
            "holes.circles": holeCircles(TOP),
            "gauge.measurements": measurements([
                { name: "孔距", value: 76.012, unit: "mm", lower: 75.95, upper: 76.05 },
                { name: "左孔直径", value: 10.004, unit: "mm", lower: 9.98, upper: 10.02 },
                { name: "右孔直径", value: 9.997, unit: "mm", lower: 9.98, upper: 10.02 },
            ]),
        },
        total: {
            elapsed_sec: 1296,
            cycles: 12840,
            pass_count: 12795,
            fail_count: 41,
            error_count: 4,
            dropped_frames: 2,
            timing_count: 12836,
            flow_ms: timing(31.6),
            latency_ms: timing(46.2),
        },
        interval: busy(31.6, 46.2),
    },
    {
        id: "side",
        part: SIDE,
        outcome: "fail",
        outputs: {
            "locate.pose": pose(SIDE),
            "defect.boxes": scratchDetection(SIDE, 0.9300000071525574),
            "gauge.measurements": measurements([
                { name: "槽宽", value: 12.071, unit: "mm", lower: 11.95, upper: 12.05 },
                { name: "板厚", value: 3.012, unit: "mm", lower: 2.95, upper: 3.05 },
            ]),
            "anomaly.result": { type: "AnomalyResult", value: { score: 0.871, heatmap: null } },
        },
        total: {
            elapsed_sec: 1296,
            cycles: 12838,
            pass_count: 12610,
            fail_count: 226,
            error_count: 2,
            timing_count: 12836,
            flow_ms: timing(58.3),
            latency_ms: timing(72.9),
        },
        interval: busy(58.3, 72.9, 9),
    },
    {
        id: "label",
        part: LABEL,
        outcome: "pass",
        outputs: {
            "locate.pose": pose(LABEL),
            "label.boxes": labelDetection(LABEL, 0.98),
            "label.offset": measurements([
                { name: "标签偏移", value: 0.21, unit: "mm", lower: null, upper: 0.5 },
            ]),
        },
        total: {
            elapsed_sec: 1296,
            cycles: 12841,
            pass_count: 12833,
            fail_count: 8,
            timing_count: 12841,
            flow_ms: timing(24.8),
            latency_ms: timing(39.5),
        },
        interval: busy(24.8, 39.5),
    },
    {
        id: "bottom",
        part: BOTTOM,
        outcome: "error",
        outputs: {},
        error: "locate.shape_match: no match with score >= 0.60 (best 0.41)",
        total: {
            elapsed_sec: 1296,
            cycles: 12839,
            pass_count: 12790,
            fail_count: 12,
            error_count: 37,
            timing_count: 12802,
            flow_ms: timing(35.4),
            latency_ms: timing(51.0),
        },
        interval: { ...busy(35.4, 51.0, 9), error_count: 1, timing_count: 9 },
    },
    {
        id: "connector",
        part: CONNECTOR,
        outcome: "pass",
        outputs: {
            "locate.pose": pose(CONNECTOR),
            "edges.lines": edgeLines(CONNECTOR),
            "gauge.measurements": measurements([
                { name: "板长", value: 120.03, unit: "mm", lower: 119.9, upper: 120.1 },
            ]),
        },
        state: "reconnecting",
        cameraMessage: "192.168.10.25 no response, reconnecting (attempt 3)",
        total: {
            elapsed_sec: 1296,
            cycles: 11902,
            pass_count: 11880,
            fail_count: 22,
            reconnect_count: 3,
            camera_error_count: 3,
            timing_count: 11902,
            flow_ms: timing(29.7),
            latency_ms: timing(44.1),
        },
        interval: { elapsed_sec: 1 },
    },
    {
        id: "pins",
        part: PINS,
        outcome: "none",
        outputs: {
            "locate.pose": pose(PINS),
            "edges.lines": edgeLines(PINS),
            "count.pins": { type: "std::int64_t", value: 12 },
        },
        total: {
            elapsed_sec: 1296,
            cycles: 12840,
            none_count: 12840,
            timing_count: 12840,
            flow_ms: timing(18.2),
            latency_ms: timing(30.7),
        },
        interval: { ...busy(18.2, 30.7, 0), fail_count: 0, none_count: 10 },
    },
];

const VIEWPORTS = [
    { width: 1366, height: 768 },
    { width: 1920, height: 1080 },
] as const;

// 页面订阅的预览图长边：hello 里还没排好版时没有，排好以后会再发一条 subscribe。
async function previewRequest(socket: FakeSocket, hello: Hello): Promise<number> {
    const fromHello = (hello.subscribe as { preview?: { max_side: number } } | undefined)?.preview;
    if (fromHello !== undefined) return fromHello.max_side;
    const deadline = Date.now() + 5000;
    while (Date.now() < deadline) {
        const message = (await Promise.race([
            socket.next(),
            new Promise((resolve) => setTimeout(resolve, deadline - Date.now())),
        ])) as { type?: string; preview?: { max_side: number } } | undefined;
        if (message?.type === "subscribe" && message.preview !== undefined) {
            return message.preview.max_side;
        }
    }
    throw new Error("页面 5 秒内没有订阅预览图");
}

// 整页、格子、图旁边那栏、每个数：内容比框大（出滚动条或被裁掉）的都列出来。
function clipped(page: Page): Promise<string[]> {
    return page.evaluate(() => {
        const out: string[] = [];
        const check = (el: Element, name: string, horizontal: boolean) => {
            const tall = el.scrollHeight > el.clientHeight + 1;
            const wide = horizontal && el.scrollWidth > el.clientWidth + 1;
            if (tall || wide) {
                out.push(
                    `${name}: 内容 ${el.scrollWidth}×${el.scrollHeight}，框 ${el.clientWidth}×${el.clientHeight}`,
                );
            }
        };
        check(document.documentElement, "页面", true);
        const main = document.querySelector("main");
        if (main !== null) check(main, "main", true);
        for (const tile of document.querySelectorAll<HTMLElement>(".tile")) {
            const id = tile.dataset.testid ?? "";
            check(tile, id, true);
            const side = tile.querySelector(".tile-side");
            if (side !== null) check(side, `${id} 的输出和计数`, false);
            for (const el of tile.querySelectorAll(".counter dt, .counter dd, .output .value")) {
                check(el, `${id} 的“${el.textContent ?? ""}”`, true);
            }
        }
        return out;
    });
}

for (const viewport of VIEWPORTS) {
    for (const count of [1, 2, 4, 6]) {
        test(`截图：${viewport.width}×${viewport.height}，${count} 个工位`, async ({
            page,
        }, testInfo) => {
            const scenes = SCENES.slice(0, count);
            const fake = await FakeStation.start(scenes.map((s) => s.id));
            try {
                fake.tokens.set("tok-eng", { user: "eng", role: "engineer" });
                // 工位多的那几张里第二个工位等 PLC 的信号拍照，看“拍一张”和没拍成的原因放不放得下。
                const onCommand = (i: number) => count >= 4 && i === 1;
                fake.run.stations = scenes.map((s, i) => ({
                    id: s.id,
                    state: s.state ?? "running",
                    camera_message: s.cameraMessage ?? "",
                    trigger: onCommand(i) ? "command" : "camera",
                    trigger_ready: onCommand(i) ? true : null,
                    total: stats({ ...s.total, missed_triggers: onCommand(i) ? 3 : 0 }),
                    backends: count >= 4 ? [{ node: "detect", backend: "infer.tensorrt" }] : [],
                }));
                // 工位多的那几张同时打开对接、带工件编号和“显卡”，看多出来的一行和字放不放得下。
                const linked = count >= 4;
                if (linked) {
                    fake.integration = {
                        config_error: null,
                        opcua: opcuaState({ sessions: 2 }),
                        mes: {
                            url: "http://192.168.1.50:8080/api/inspection",
                            state: "retrying",
                            pending: 37,
                            sent: 35975,
                            rejected: 0,
                            last_sent_at: null,
                            last_error: {
                                time: "2026-12-11T09:21:30.000+08:00",
                                record: 1024,
                                message: "no reply: Could not establish connection",
                            },
                        },
                        plc: {
                            address: "192.168.1.20:502",
                            connected: true,
                            error: null,
                            stations: [],
                        },
                    };
                }
                await page.setViewportSize(viewport);
                await page.addInitScript(() =>
                    sessionStorage.setItem("openinspect.token", "tok-eng"),
                );
                await page.goto(fake.url());
                const { socket, hello } = await fake.accept();
                const maxSide = await previewRequest(socket, hello);

                socket.sendJson({
                    type: "stats",
                    time: "2026-12-11T09:21:36.000+08:00",
                    stations: scenes.map((s, i) => ({
                        id: s.id,
                        state: s.state ?? "running",
                        interval: stats(s.interval),
                        total: stats({ ...s.total, missed_triggers: onCommand(i) ? 3 : 0 }),
                    })),
                });
                scenes.forEach((s, i) => {
                    const seq = (s.total.cycles ?? 0) + 1;
                    const size = previewSize(s.part.source_width, s.part.source_height, maxSide);
                    const image = renderPart(s.part, size.width, size.height, i + 1);
                    socket.sendJson(
                        cycle(
                            s.id,
                            seq,
                            s.outcome,
                            s.outputs,
                            s.error,
                            linked ? `SN20261211-${seq}` : null,
                        ),
                    );
                    const { pixels, ...header } = image;
                    socket.sendBinary(encodeImage({ station: s.id, seq, ...header }, pixels));
                });
                if (linked) {
                    socket.sendJson({
                        type: "trigger_missed",
                        time: "2026-12-11T09:21:36.120+08:00",
                        station: scenes[1]!.id,
                        trigger_id: null,
                        reason: "busy",
                    });
                    await expect(page.getByTestId("trigger-missed")).toBeVisible();
                }
                for (const s of scenes) {
                    const canvas = page.getByTestId(`station-${s.id}`).getByTestId("preview");
                    const seq = (s.total.cycles ?? 0) + 1;
                    await expect(canvas).toHaveAttribute("data-seq", String(seq));
                }
                await expect(page.getByTestId("connection")).toHaveText("已连接");
                await expect(page.getByTestId("integration-mes")).toHaveCount(linked ? 1 : 0);
                await page.evaluate(async () => {
                    await document.fonts.ready;
                });

                expect(await clipped(page)).toEqual([]);
                const name = `run-${viewport.width}x${viewport.height}-${count}.png`;
                await page.screenshot({ path: testInfo.outputPath(name) });
            } finally {
                await fake.dispose();
            }
        });
    }
}

for (const viewport of VIEWPORTS)
    for (const count of [2, 4, 8]) {
        test(
            "多相机截图 " + viewport.width + "×" + viewport.height + " " + count + " 台",
            async ({ page }, info) => {
                const fake = await FakeStation.start(["box"]);
                try {
                    const names = [
                        "top",
                        "side",
                        "label",
                        "bottom",
                        "connector",
                        "pins",
                        "front",
                        "back",
                    ].slice(0, count);
                    const s = fake.setMulti(names);
                    const scenes = names.map((_, i) => SCENES[i % SCENES.length]!);
                    s.total = stats({ ...scenes[0]!.total, missed_triggers: 3 });
                    fake.tokens.set("tok-eng", { user: "eng", role: "engineer" });
                    await page.setViewportSize(viewport);
                    await page.addInitScript(() =>
                        sessionStorage.setItem("openinspect.token", "tok-eng"),
                    );
                    await page.goto(fake.url());
                    const { socket, hello } = await fake.accept();
                    const maxSide = await previewRequest(socket, hello);
                    const seq = s.total.cycles;
                    const images = scenes.map(({ part: p }, i) => ({
                        input: names[i]!,
                        width: p.source_width,
                        height: p.source_height,
                        channels: p.channels,
                        depth: "u8",
                        offset_ms: i,
                        frame_id: seq,
                    }));
                    const outputs = Object.fromEntries(
                        Object.entries(scenes[0]!.outputs).map(([key, value]) => [
                            key,
                            { ...value, input: "top" },
                        ]),
                    );
                    socket.sendJson({ ...cycle("box", seq, "pass", outputs), images });
                    scenes.forEach(({ part: p }, i) => {
                        const size = previewSize(p.source_width, p.source_height, maxSide);
                        const { pixels, ...h } = renderPart(p, size.width, size.height, i + 1);
                        socket.sendBinary(
                            encodeImage({ station: "box", seq, input: names[i]!, ...h }, pixels),
                        );
                    });
                    const previews = page.getByTestId("preview");
                    await expect(previews).toHaveCount(count);
                    for (let i = 0; i < count; i++)
                        await expect(previews.nth(i)).toHaveAttribute("data-seq", String(seq));
                    await page.evaluate(async () => {
                        await document.fonts.ready;
                    });
                    expect(await clipped(page)).toEqual([]);
                    await page.screenshot({
                        path: info.outputPath(
                            "multi-" +
                                viewport.width +
                                "x" +
                                viewport.height +
                                "-" +
                                count +
                                ".png",
                        ),
                    });
                    socket.sendJson({
                        type: "trigger_missed",
                        station: "box",
                        reason: "no_image",
                        missing: ["side"],
                        trigger_id: null,
                        time: "2026-12-11T09:21:36.120+08:00",
                    });
                    await expect(page.getByTestId("trigger-missed")).toContainText(
                        "少了 side 的图",
                    );
                    socket.sendJson({
                        type: "camera",
                        station: "box",
                        input: "side",
                        event: "disconnected",
                        station_state: "reconnecting",
                        message: "断线",
                    });
                    await expect(page.locator(".camera-cell").nth(1)).toContainText("断线");
                    s.pairing = { window_ms: 50, min_interval_ms: 80.04, max_offset_ms: 8 };
                    await expect(page.getByTestId("pair-warning")).toHaveText(
                        "配对窗口 50 毫秒太大，两件最短只隔 80.0 毫秒，请调小。",
                    );
                } finally {
                    await fake.dispose();
                }
            },
        );
    }
