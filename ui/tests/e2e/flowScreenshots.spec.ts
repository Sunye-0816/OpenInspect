// Copyright 2026 The OpenInspect Authors
// SPDX-License-Identifier: Apache-2.0
//
// 流程编辑器的截图：1366×768 和 1920×1080 下改流程（选中卡尺看参数）和试跑（结果写在节点下面、画在图上，
// 选中卡尺看它的输出）。算子按真插件的名字、端口和参数写，流程、帧、样图和试跑结果都是固定的（假服务，
// 图是 parts.ts 的合成零件图），截图存进测试的输出目录（CI 上传为 ui-test-results）。同时检查整页不出
// 滚动条，栏里的按钮、节点的标题、端口和结果的字没有被裁掉。

import { expect, type Page, test } from "@playwright/test";
import type { OperatorInfo, ParamInfo, PortInfo, TryNodeResult } from "../../src/api/types";
import type { OutputValue } from "../../src/live/messages";
import { type FakeImage, FakeStation, flowFile, tryResult } from "./fakeStation";
import { edgeLines, holeCircles, measurements, type Part, pose, renderPart } from "./parts";

const VIEWPORTS = [
    { width: 1366, height: 768 },
    { width: 1920, height: 1080 },
];

function param(
    name: string,
    label: string,
    type: string,
    def: unknown,
    more: Partial<ParamInfo> = {},
): ParamInfo {
    return {
        name,
        label,
        description: `${name} (screenshots)`,
        type,
        default: def,
        unit: "",
        choices: [],
        advanced: false,
        ...more,
    };
}

function choices(...list: [string, string][]): Pick<ParamInfo, "choices"> {
    return { choices: list.map(([value, label]) => ({ value, label })) };
}

function operator(
    name: string,
    label: string,
    inputs: PortInfo[],
    outputs: PortInfo[],
    params: ParamInfo[] = [],
    sideEffects = false,
): OperatorInfo {
    return {
        name,
        label,
        version: "1.0.0",
        license: "Apache-2.0",
        summary: `${name} (screenshots)`,
        side_effects: sideEffects,
        inputs,
        outputs,
        params,
    };
}

const IMAGE: PortInfo = { name: "image", type: "Image", label: "图像" };
const POSES: PortInfo = { name: "poses", type: "std::vector<Pose2D>", label: "定位位姿" };
const MEASUREMENTS: PortInfo = {
    name: "measurements",
    type: "std::vector<Measurement>",
    label: "测量值",
};
const EDGES: PortInfo = { name: "edges", type: "std::vector<Pose2D>", label: "边缘点" };
const OUTLIERS: PortInfo = { name: "outliers", type: "std::vector<Pose2D>", label: "离群点" };
const PX = { unit: "px" };

// 名字、端口和参数同真插件（plugins/ 下各算子的 info()），参数只取一部分。
const OPERATORS: OperatorInfo[] = [
    operator(
        "locate.shape_match",
        "形状匹配定位",
        [IMAGE],
        [{ name: "poses", type: "std::vector<Pose2D>", label: "位姿" }],
        [
            param("template_path", "模板图", "std::string", ""),
            param("angle_min", "最小角度", "double", 0, { min: -360, max: 360, unit: "°" }),
            param("angle_max", "最大角度", "double", 0, { min: -360, max: 360, unit: "°" }),
            param("min_score", "最低分数", "double", 0.7, { min: 0, max: 1 }),
            param("max_matches", "最多几个", "std::int64_t", 1, { min: 1, max: 100 }),
            param("num_features", "特征点数", "std::int64_t", 128, {
                min: 16,
                max: 8192,
                advanced: true,
            }),
        ],
    ),
    operator(
        "measure.find_circle_fixtured",
        "找圆（跟随定位）",
        [IMAGE, POSES],
        [
            { name: "circles", type: "std::vector<Circle2D>", label: "圆" },
            MEASUREMENTS,
            EDGES,
            OUTLIERS,
        ],
        [
            param("center_x", "中心 X", "double", 0, PX),
            param("center_y", "中心 Y", "double", 0, PX),
            param("radius", "半径", "double", 50, { min: 1, max: 100000, unit: "px" }),
            param(
                "search_direction",
                "搜索方向",
                "std::string",
                "outward",
                choices(["outward", "由内向外"], ["inward", "由外向内"]),
            ),
        ],
    ),
    operator(
        "measure.find_line_fixtured",
        "找直线（跟随定位）",
        [IMAGE, POSES],
        [
            { name: "lines", type: "std::vector<Line2D>", label: "直线" },
            MEASUREMENTS,
            EDGES,
            OUTLIERS,
        ],
        [
            param("start_x", "起点 X", "double", 0, PX),
            param("start_y", "起点 Y", "double", 0, PX),
            param("end_x", "终点 X", "double", 100, PX),
            param("end_y", "终点 Y", "double", 0, PX),
        ],
    ),
    operator(
        "measure.caliper_fixtured",
        "卡尺测量（跟随定位）",
        [IMAGE, POSES],
        [MEASUREMENTS, EDGES],
        [
            param("center_x", "中心 X", "double", 0, PX),
            param("center_y", "中心 Y", "double", 0, PX),
            param("angle_deg", "搜索方向", "double", 0, { min: -360, max: 360, unit: "°" }),
            param("length", "长度", "double", 100, { min: 3, max: 100000, unit: "px" }),
            param("width", "宽度", "double", 10, { min: 1, max: 100000, unit: "px" }),
            param(
                "polarity",
                "极性",
                "std::string",
                "any",
                choices(
                    ["dark_to_light", "暗到亮"],
                    ["light_to_dark", "亮到暗"],
                    ["any", "都可以"],
                ),
            ),
            param(
                "mode",
                "测量方式",
                "std::string",
                "edge",
                choices(["edge", "单条边（到中心的距离）"], ["pair", "一对边（两边之间的距离）"]),
            ),
            param("sigma", "平滑", "double", 1.5, {
                min: 0.3,
                max: 20,
                unit: "px",
                advanced: true,
            }),
            param("min_contrast", "最小对比度", "double", 20, {
                min: 1,
                max: 65535,
                unit: "灰度/px",
            }),
            param("name", "测量名", "std::string", "caliper"),
            param("lower", "下限", "double", 0),
            param("upper", "上限", "double", 0),
            param("calibration_path", "标定文件", "std::string", ""),
        ],
    ),
    operator(
        "io.modbus_tcp",
        "输出到 PLC（Modbus TCP）",
        [MEASUREMENTS],
        [{ name: "sequence", type: "std::int64_t", label: "序号" }],
        [
            param("host", "PLC 地址", "std::string", ""),
            param("port", "端口", "std::int64_t", 502, { min: 1, max: 65535 }),
        ],
        true,
    ),
    operator("measure.intersect_line_line", "两线交点", [], []),
    operator("measure.circle_centers", "取圆心", [], []),
    operator("calib.to_world", "位姿换算到毫米", [], []),
    operator("detect.rf_detr", "目标检测（RF-DETR）", [IMAGE], []),
    operator("anomaly.dinomaly", "缺陷检测（Dinomaly）", [IMAGE], []),
];

const FIXTURED = { image: "input.image", poses: "locate.poses" };

const FLOW = {
    format: "openinspect.flow",
    version: 1,
    name: "顶面尺寸",
    description: "定位后量两个孔、两条长边和板宽，板宽发给 PLC。",
    inputs: [{ name: "image", type: "Image" }],
    nodes: [
        {
            id: "locate",
            op: "locate.shape_match",
            params: { template_path: "templates/top.png", angle_min: -15, angle_max: 15 },
            inputs: { image: "input.image" },
        },
        {
            id: "holes",
            op: "measure.find_circle_fixtured",
            params: { center_x: -495, radius: 90 },
            inputs: FIXTURED,
        },
        {
            id: "edges",
            op: "measure.find_line_fixtured",
            params: { start_x: -600, start_y: -410, end_x: 600, end_y: -410 },
            inputs: FIXTURED,
        },
        {
            id: "width",
            op: "measure.caliper_fixtured",
            params: {
                angle_deg: 90,
                length: 1000,
                width: 40,
                mode: "pair",
                name: "宽",
                lower: 11.9,
                upper: 12.1,
                calibration_path: "calib/top.json",
            },
            inputs: FIXTURED,
        },
        {
            id: "plc",
            op: "io.modbus_tcp",
            params: { host: "192.168.1.10" },
            inputs: { measurements: "width.measurements" },
        },
    ],
    outputs: ["locate.poses", "holes.circles", "edges.lines", "width.measurements"],
};

function part(angle: number, dx = 0): Part {
    const size = { source_width: 2448, source_height: 2048, channels: 1 } as const;
    return { ...size, cx: 1210 + dx, cy: 1040, width: 1500, height: 820, angle_deg: angle };
}

function image(p: Part, seed: number): FakeImage {
    return {
        width: p.source_width,
        height: p.source_height,
        channels: 1,
        render: (w, h) => renderPart(p, w, h, seed).pixels,
    };
}

// 板子坐标（沿板长 u、板宽 v）到原图坐标，同 parts.ts。
function onPart(p: Part, u: number, v: number) {
    const t = (p.angle_deg * Math.PI) / 180;
    return {
        x_px: p.cx + u * Math.cos(t) + v * Math.sin(t),
        y_px: p.cy - u * Math.sin(t) + v * Math.cos(t),
    };
}

const PARTS = [part(4), part(-2, 30), part(1, -20)];

function time(second: number): string {
    return `2026-12-12T09:30:${String(second).padStart(2, "0")}.000+08:00`;
}

// 试跑结果：最新的一帧上定位、两个孔、两条长边、卡尺量板宽的两个边缘点；PLC 跳过。
function outputsOf(p: Part): Record<string, Record<string, OutputValue>> {
    const located = pose(p);
    return {
        locate: { poses: { type: "std::vector<Pose2D>", value: [located.value] } },
        holes: { circles: holeCircles(p) },
        edges: { lines: edgeLines(p) },
        width: {
            measurements: measurements([
                { name: "宽", value: 12.034, unit: "mm", lower: 11.9, upper: 12.1 },
            ]),
            edges: {
                type: "std::vector<Pose2D>",
                value: [-1, 1].map((s) => ({
                    ...onPart(p, 0, (s * p.height) / 2),
                    angle_deg: p.angle_deg + 90,
                    scale: 1,
                    score: 0.98,
                })),
            },
        },
    };
}

const ELAPSED: Record<string, number> = { locate: 12.3, holes: 4.1, edges: 3.2, width: 1.5 };

async function start(page: Page, viewport: { width: number; height: number }) {
    const fake = await FakeStation.start(["top"]);
    fake.registry = { operators: OPERATORS, backends: [], camera_drivers: [] };
    fake.flows.set("top", flowFile("top", FLOW));
    fake.tokens.set("tok-eng", { user: "eng", role: "engineer" });
    fake.setRunState("stopped");
    fake.frames.set(
        "top",
        PARTS.map((p, i) => ({
            info: {
                seq: 12 - i,
                frame_id: 112 - i,
                time: time(12 - i),
                width: 2448,
                height: 2048,
                channels: 1,
                depth: "u8",
            },
            image: image(p, i + 1),
        })),
    );
    fake.samples.push({
        info: {
            id: 3,
            name: "偏转样图.png",
            width: 2448,
            height: 2048,
            channels: 1,
            depth: "u8",
            uploaded_by: "eng",
            time: time(1),
        },
        image: image(part(8, 40), 9),
    });
    const newest = PARTS[0] as Part;
    fake.tryReply = (_station, body) => {
        const r = tryResult(body, { width: 2448, height: 2048, channels: 1 }, outputsOf(newest));
        const nodes = r.nodes.map((n): TryNodeResult =>
            n.id === "plc"
                ? { ...n, state: "skipped", elapsed_ms: null }
                : { ...n, elapsed_ms: ELAPSED[n.id] ?? 1 },
        );
        return { status: 200, body: { ...r, nodes, total_ms: 21.1, load_ms: 35.2 } };
    };
    await page.setViewportSize(viewport);
    await page.addInitScript(() => sessionStorage.setItem("openinspect.token", "tok-eng"));
    await page.goto(fake.url());
    await fake.accept();
    await page.getByRole("button", { name: "流程", exact: true }).click();
    await page.getByTestId("flow-edit").click();
    await expect(page.getByTestId("flow-lock-status")).toHaveText(
        "正在改：这个流程锁在你手里，别人这时不能改。",
    );
    return fake;
}

function node(page: Page, id: string) {
    return page.getByTestId(`rf__node-${id}`);
}

// 开关试跑面板时画布重新挂载、适应窗口：等节点不再动。
async function settled(page: Page) {
    let last = "";
    await expect(async () => {
        const now = JSON.stringify(await node(page, "plc").boundingBox());
        const same = now === last;
        last = now;
        expect(same).toBe(true);
    }).toPass({ intervals: [100] });
}

// 整页出滚动条，栏里的按钮、节点的字（标题、ID、端口、试跑结果）被裁掉的都列出来。
function clipped(page: Page): Promise<string[]> {
    return page.evaluate(() => {
        const out: string[] = [];
        const check = (el: Element, name: string, vertical: boolean) => {
            const wide = el.scrollWidth > el.clientWidth + 1;
            const tall = vertical && el.scrollHeight > el.clientHeight + 1;
            if (wide || tall) {
                out.push(
                    `${name}: 内容 ${el.scrollWidth}×${el.scrollHeight}，框 ${el.clientWidth}×${el.clientHeight}`,
                );
            }
        };
        check(document.documentElement, "页面", true);
        const main = document.querySelector("main");
        if (main !== null) check(main, "main", true);
        for (const bar of document.querySelectorAll(
            ".flow-bar, .flow-edit-bar, .try-bar, .try-layers, .param-panel, .try-panel",
        )) {
            check(bar, bar.className, false);
        }
        const texts = ".flow-node-title, .flow-node-id, .port-label, .flow-node-result";
        for (const el of document.querySelectorAll(texts)) {
            check(el, `${el.className}“${el.textContent ?? ""}”`, false);
        }
        return out;
    });
}

for (const viewport of VIEWPORTS) {
    const size = `${viewport.width}x${viewport.height}`;

    test(`截图：${viewport.width}×${viewport.height}，改流程`, async ({ page }, testInfo) => {
        const fake = await start(page, viewport);
        try {
            await settled(page);
            await node(page, "width").locator(".flow-node-head").click();
            const length = page.getByTestId("param-panel").locator('[data-param="length"] input');
            await length.fill("1200");
            await length.press("Enter");
            await expect(page.getByTestId("flow-lock-status")).toHaveText(
                "正在改：有改动还没保存。这个流程锁在你手里，别人这时不能改。",
            );
            await page.evaluate(async () => {
                await document.fonts.ready;
            });
            expect(await clipped(page)).toEqual([]);
            await page.screenshot({ path: testInfo.outputPath(`flow-edit-${size}.png`) });
        } finally {
            await fake.dispose();
        }
    });

    test(`截图：${viewport.width}×${viewport.height}，试跑`, async ({ page }, testInfo) => {
        const fake = await start(page, viewport);
        try {
            await page.getByTestId("flow-try-toggle").click();
            const panel = page.getByTestId("try-panel");
            await expect(panel.locator(".try-choice")).toHaveCount(4);
            await expect(panel.locator(".try-thumb.empty")).toHaveCount(0);
            await page.getByTestId("try-run").click();
            await expect(page.getByTestId("try-status")).toContainText("跑完了");
            await expect(page.getByTestId("try-image")).toHaveAttribute("data-shapes", "7");
            await settled(page);
            await node(page, "width").locator(".flow-node-head").click();
            const outputs = page.getByTestId("try-outputs");
            await outputs.scrollIntoViewIfNeeded();
            await page.evaluate(async () => {
                await document.fonts.ready;
            });
            expect(await clipped(page)).toEqual([]);
            await page.screenshot({ path: testInfo.outputPath(`flow-try-${size}.png`) });
        } finally {
            await fake.dispose();
        }
    });
}
