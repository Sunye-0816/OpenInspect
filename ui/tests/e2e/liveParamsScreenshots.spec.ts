// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 运行画面“调参数”栏截图（任务 041）：1366×768 和 1920×1080，1 个工位和 4 个工位，
// 栏打开、改了一项、应用之后各一张。同时检查不出整页滚动条、格子没挤到被裁掉、“调参数”和“应用”按钮都在视口内。

import { expect, type Page, test } from "@playwright/test";
import type { OperatorInfo, ParamInfo, PortInfo, StationStats } from "../../src/api/types";
import type { CycleMessage, OutputValue } from "../../src/live/messages";
import {
    cycle,
    encodeImage,
    type FakeSocket,
    FakeStation,
    flowFile,
    type Hello,
    stats,
} from "./fakeStation";
import {
    holeCircles,
    labelDetection,
    measurements,
    type Part,
    pose,
    previewSize,
    renderPart,
    scratchDetection,
} from "./parts";

const VIEWPORTS = [
    { width: 1366, height: 768 },
    { width: 1920, height: 1080 },
] as const;

function port(name: string, type: string, label: string): PortInfo {
    return { name, type, label };
}

function param(p: Partial<ParamInfo> & Pick<ParamInfo, "name" | "label" | "type">): ParamInfo {
    return {
        description: `${p.name}`,
        default: "",
        unit: "",
        choices: [],
        advanced: false,
        ...p,
    };
}

const OPERATORS: OperatorInfo[] = [
    {
        name: "measure.width",
        label: "尺寸测量",
        version: "1.0.0",
        license: "Apache-2.0",
        summary: "Measure",
        side_effects: false,
        inputs: [port("image", "Image", "图像")],
        outputs: [port("measurements", "std::vector<Measurement>", "测量值")],
        params: [
            param({
                name: "lower",
                label: "下限",
                type: "double",
                default: 11.95,
                min: 0,
                max: 100,
                unit: "mm",
            }),
            param({
                name: "upper",
                label: "上限",
                type: "double",
                default: 12.05,
                min: 0,
                max: 100,
                unit: "mm",
            }),
        ],
    },
    {
        name: "detect.rf_detr",
        label: "缺陷检测",
        version: "1.0.0",
        license: "Apache-2.0",
        summary: "Detect",
        side_effects: false,
        inputs: [port("image", "Image", "图像")],
        outputs: [port("detections", "std::vector<Detection>", "目标")],
        params: [
            param({ name: "model_path", label: "模型", type: "std::string", needs_stop: true }),
            param({
                name: "score_threshold",
                label: "置信度阈值",
                type: "double",
                default: 0.5,
                min: 0,
                max: 1,
            }),
            param({
                name: "max_detections",
                label: "最多检出",
                type: "std::int64_t",
                default: 100,
                min: 1,
                max: 1000,
                advanced: true,
            }),
        ],
    },
];

const FLOW = {
    format: "openinspect.flow",
    version: 1,
    inputs: [{ name: "image", type: "Image" }],
    nodes: [
        {
            id: "gauge",
            op: "measure.width",
            inputs: { image: "input.image" },
            params: { lower: 11.95, upper: 12.05 },
        },
        {
            id: "detect",
            op: "detect.rf_detr",
            inputs: { image: "input.image" },
            params: { model_path: "models/defect/model.onnx", score_threshold: 0.5 },
        },
    ],
};

interface Scene {
    id: string;
    part: Part;
    outcome: CycleMessage["outcome"];
    outputs: Record<string, OutputValue>;
    total: Partial<StationStats>;
    interval: Partial<StationStats>;
}

const MONO = { source_width: 2448, source_height: 2048, channels: 1 } as const;
const COLOR = { source_width: 1920, source_height: 1200, channels: 3 } as const;

function timing(p95: number) {
    return { mean: p95 * 0.82, p50: p95 * 0.8, p95, max: p95 * 1.3 };
}

function busy(flowP95: number, latencyP95: number): Partial<StationStats> {
    return {
        elapsed_sec: 1,
        cycles: 10,
        pass_count: 10,
        timing_count: 10,
        flow_ms: timing(flowP95),
        latency_ms: timing(latencyP95),
        rate_per_sec: 9.9,
    };
}

const TOP: Part = { ...MONO, cx: 1236, cy: 1010, width: 1560, height: 900, angle_deg: 2.4 };
const SIDE: Part = {
    ...MONO,
    cx: 1200,
    cy: 1050,
    width: 1520,
    height: 880,
    angle_deg: -1.2,
    scratch: true,
};
const LABEL: Part = {
    ...COLOR,
    cx: 980,
    cy: 590,
    width: 1240,
    height: 700,
    angle_deg: -0.8,
    label: true,
};
const BOTTOM: Part = { ...MONO, cx: 1580, cy: 1330, width: 1560, height: 900, angle_deg: 14 };

const SCENES: Scene[] = [
    {
        id: "top",
        part: TOP,
        outcome: "pass",
        outputs: {
            "locate.pose": pose(TOP),
            "holes.circles": holeCircles(TOP),
            "gauge.measurements": measurements([
                { name: "槽宽", value: 12.034, unit: "mm", lower: 11.95, upper: 12.05 },
                { name: "孔距", value: 76.012, unit: "mm", lower: 75.95, upper: 76.05 },
            ]),
        },
        total: {
            elapsed_sec: 1296,
            cycles: 36012,
            pass_count: 35920,
            fail_count: 92,
            timing_count: 36012,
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
            "defect.boxes": scratchDetection(SIDE, 0.93),
            "gauge.measurements": measurements([
                { name: "槽宽", value: 12.071, unit: "mm", lower: 11.95, upper: 12.05 },
            ]),
        },
        total: {
            elapsed_sec: 1296,
            cycles: 35876,
            pass_count: 35640,
            fail_count: 236,
            timing_count: 35876,
            flow_ms: timing(48.3),
            latency_ms: timing(62.9),
        },
        interval: busy(48.3, 62.9),
    },
    {
        id: "label",
        part: LABEL,
        outcome: "pass",
        outputs: {
            "locate.pose": pose(LABEL),
            "label.boxes": labelDetection(LABEL, 0.98),
        },
        total: {
            elapsed_sec: 1296,
            cycles: 35910,
            pass_count: 35905,
            fail_count: 5,
            timing_count: 35910,
            flow_ms: timing(24.1),
            latency_ms: timing(35.4),
        },
        interval: busy(24.1, 35.4),
    },
    {
        id: "bottom",
        part: BOTTOM,
        outcome: "pass",
        outputs: {
            "locate.pose": pose(BOTTOM),
        },
        total: {
            elapsed_sec: 1296,
            cycles: 35900,
            pass_count: 35898,
            fail_count: 2,
            timing_count: 35900,
            flow_ms: timing(28.5),
            latency_ms: timing(41.2),
        },
        interval: busy(28.5, 41.2),
    },
];

async function previewRequest(socket: FakeSocket, hello: Hello): Promise<number> {
    const initial = (hello.subscribe?.preview as { max_side?: number } | null | undefined)
        ?.max_side;
    if (typeof initial === "number" && initial > 0) return initial;
    const deadline = Date.now() + 5000;
    while (Date.now() < deadline) {
        const message = (await Promise.race([
            socket.next(),
            new Promise<undefined>((r) => setTimeout(() => r(undefined), 500)),
        ])) as { type?: string; preview?: { max_side: number } } | undefined;
        if (message?.type === "subscribe" && message.preview !== undefined) {
            return message.preview.max_side;
        }
    }
    throw new Error("页面 5 秒内没有订阅预览图");
}

function layoutProblems(page: Page): Promise<string[]> {
    return page.evaluate(() => {
        const out: string[] = [];
        const vw = window.innerWidth;
        const vh = window.innerHeight;
        const checkScroll = (el: Element, name: string) => {
            if (el.scrollHeight > el.clientHeight + 1 || el.scrollWidth > el.clientWidth + 1) {
                out.push(
                    `${name} 超出: 内容 ${el.scrollWidth}×${el.scrollHeight}，框 ${el.clientWidth}×${el.clientHeight}`,
                );
            }
        };
        const checkInViewport = (el: Element | null, name: string) => {
            if (el === null) {
                out.push(`缺少 ${name}`);
                return;
            }
            const r = el.getBoundingClientRect();
            if (
                r.width < 1 ||
                r.height < 1 ||
                r.left < 0 ||
                r.top < 0 ||
                r.right > vw + 1 ||
                r.bottom > vh + 1
            ) {
                out.push(
                    `${name} 未完整显示在视口内 (${Math.round(r.left)},${Math.round(r.top)}..${Math.round(r.right)},${Math.round(r.bottom)} / ${vw}×${vh})`,
                );
            }
        };
        checkScroll(document.documentElement, "页面");
        const main = document.querySelector("main");
        if (main !== null) checkScroll(main, "main");
        for (const tile of document.querySelectorAll<HTMLElement>(".tile")) {
            const id = tile.dataset.testid ?? "";
            checkScroll(tile, id);
            checkInViewport(
                tile.querySelector('[data-testid="live-params-open"]'),
                `${id} 调参数按钮`,
            );
            const preview = tile.querySelector(".preview");
            if (preview !== null) {
                const pr = preview.getBoundingClientRect();
                if (pr.width < 160 || pr.height < 100) {
                    out.push(`${id} 预览区过小 (${Math.round(pr.width)}×${Math.round(pr.height)})`);
                }
            }
        }
        checkInViewport(document.querySelector('[data-testid="live-params-apply"]'), "应用按钮");
        return out;
    });
}

for (const viewport of VIEWPORTS) {
    for (const count of [1, 4]) {
        test(`调参数截图：${viewport.width}×${viewport.height}，${count} 个工位`, async ({
            page,
        }, testInfo) => {
            const scenes = SCENES.slice(0, count);
            const fake = await FakeStation.start(scenes.map((s) => s.id));
            try {
                fake.registry = { operators: OPERATORS, backends: [], camera_drivers: [] };
                fake.tokens.set("tok-eng", { user: "eng", role: "engineer" });
                const shared = count === 4 ? ["side"] : [];
                fake.flows.set("top", flowFile("top", structuredClone(FLOW), shared));
                fake.run.stations = scenes.map((s) => ({
                    id: s.id,
                    state: "running",
                    camera_message: "",
                    trigger: "camera",
                    trigger_ready: null,
                    total: stats(s.total),
                    backends: [],
                    flow_revision:
                        s.id === "top" || shared.includes(s.id) ? "0123456789abcdef" : "rev-other",
                }));
                fake.paramNextSeq.set("top", 36013);
                fake.paramNextSeq.set("side", 35877);

                await page.setViewportSize(viewport);
                await page.addInitScript(() =>
                    sessionStorage.setItem("openinspect.token", "tok-eng"),
                );
                await page.goto(fake.url());
                const { socket, hello } = await fake.accept();
                const maxSide = await previewRequest(socket, hello);

                socket.sendJson({
                    type: "stats",
                    time: "2026-12-25T10:15:00.000+08:00",
                    stations: scenes.map((s) => ({
                        id: s.id,
                        state: "running",
                        interval: stats(s.interval),
                        total: stats(s.total),
                    })),
                });
                scenes.forEach((s, i) => {
                    const seq = (s.total.cycles ?? 0) + 1;
                    const size = previewSize(s.part.source_width, s.part.source_height, maxSide);
                    const image = renderPart(s.part, size.width, size.height, i + 1);
                    socket.sendJson(cycle(s.id, seq, s.outcome, s.outputs));
                    const { pixels, ...header } = image;
                    socket.sendBinary(encodeImage({ station: s.id, seq, ...header }, pixels));
                });
                for (const s of scenes) {
                    await expect(
                        page.getByTestId(`station-${s.id}`).getByTestId("preview"),
                    ).toHaveAttribute("data-seq", String((s.total.cycles ?? 0) + 1));
                }
                await page.evaluate(async () => {
                    await document.fonts.ready;
                });

                const prefix = `live-params-${viewport.width}x${viewport.height}-${count}`;

                // 1. 栏打开
                await page.getByTestId("station-top").getByTestId("live-params-open").click();
                const drawer = page.getByTestId("live-params-drawer");
                await expect(drawer.locator('[data-param="upper"] input')).toBeEnabled();
                expect(await layoutProblems(page)).toEqual([]);
                await page.screenshot({ path: testInfo.outputPath(`${prefix}-1-open.png`) });

                // 2. 改了一项（上限 12.05 -> 12.08）
                await drawer.locator('[data-param="upper"] input').fill("12.08");
                await expect(drawer.getByTestId("live-params-changes")).toContainText(
                    "上限 12.05 → 12.08",
                );
                expect(await layoutProblems(page)).toEqual([]);
                await page.screenshot({ path: testInfo.outputPath(`${prefix}-2-edited.png`) });

                // 3. 应用之后
                await drawer.getByTestId("live-params-apply").click();
                await expect(drawer.getByTestId("live-params-applied")).toContainText(
                    "从第 36013 件起用新参数",
                );
                expect(await layoutProblems(page)).toEqual([]);
                await page.screenshot({ path: testInfo.outputPath(`${prefix}-3-applied.png`) });
            } finally {
                await fake.dispose();
            }
        });
    }
}
